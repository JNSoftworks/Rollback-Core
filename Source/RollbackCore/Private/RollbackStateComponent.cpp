// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Replay no longer samples live input, velocity is restored, snapshot properties are
// validated, and buffers evict by window; see the "FORK:" notes below.

#include "RollbackStateComponent.h"
#include "Components/PrimitiveComponent.h"
#include "GameFramework/Actor.h"
#include "GameFramework/MovementComponent.h"
#include "RollbackCore.h"
#include "RollbackManager.h"
#include "RollbackNetSubsystem.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/Crc.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"

namespace RollbackCore::StateValidation
{
    /**
     * FORK: rejects SaveGame properties that cannot be part of a rollback snapshot.
     *
     * Snapshots are written through FObjectAndNameAsStringProxyArchive, which encodes
     * every UObject reference as its full path name. Instance names differ per peer
     * (BP_Fighter_C_0 here, BP_Fighter_C_2 there), so one such property makes the
     * snapshot bytes - and with them the desync checksum - depend on local object
     * naming, guaranteeing a permanent false desync. It also costs a string write per
     * property per entity per frame.
     *
     * Rollback state must be plain data: numbers, bools, enums, FName/FString handles,
     * and structs/containers of those. Look up objects by id at use time instead.
     */
    static bool IsUnsupportedLeafProperty(const FProperty* Property)
    {
        return Property->IsA<FObjectPropertyBase>()
            || Property->IsA<FInterfaceProperty>()
            || Property->IsA<FDelegateProperty>()
            || Property->IsA<FMulticastDelegateProperty>();
    }

    static bool ContainsUnsupportedProperty(const FProperty* Property, int32 Depth, FString& OutOffendingPath)
    {
        if (!Property || Depth > 4)
        {
            return false;
        }

        if (IsUnsupportedLeafProperty(Property))
        {
            OutOffendingPath = Property->GetName();
            return true;
        }

        auto Descend = [Depth, &OutOffendingPath](const FProperty* Inner, const FProperty* Outer)
        {
            if (ContainsUnsupportedProperty(Inner, Depth + 1, OutOffendingPath))
            {
                OutOffendingPath = Outer->GetName() + TEXT(".") + OutOffendingPath;
                return true;
            }
            return false;
        };

        if (const FArrayProperty* ArrayProperty = CastField<FArrayProperty>(Property))
        {
            return Descend(ArrayProperty->Inner, Property);
        }
        if (const FSetProperty* SetProperty = CastField<FSetProperty>(Property))
        {
            return Descend(SetProperty->ElementProp, Property);
        }
        if (const FMapProperty* MapProperty = CastField<FMapProperty>(Property))
        {
            return Descend(MapProperty->KeyProp, Property) || Descend(MapProperty->ValueProp, Property);
        }
        if (const FStructProperty* StructProperty = CastField<FStructProperty>(Property))
        {
            for (TFieldIterator<FProperty> It(StructProperty->Struct); It; ++It)
            {
                if (Descend(*It, Property))
                {
                    return true;
                }
            }
        }

        return false;
    }
}

URollbackStateComponent::URollbackStateComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
}

void URollbackStateComponent::BeginPlay()
{
    Super::BeginPlay();

    AActor* Owner = GetOwner();
    if (Owner)
    {
        // Automatically cache all Blueprint variables marked as "SaveGame"
        for (TFieldIterator<FProperty> It(Owner->GetClass()); It; ++It)
        {
            if (!It->HasAnyPropertyFlags(CPF_SaveGame))
            {
                continue;
            }

            // FORK: fail loudly rather than silently snapshotting a peer-dependent
            // value. The property is dropped from the snapshot so the checksum stays
            // comparable across peers; the log says exactly what to remove.
            FString OffendingPath;
            if (RollbackCore::StateValidation::ContainsUnsupportedProperty(*It, 0, OffendingPath))
            {
                UE_LOG(LogRollbackCore, Error,
                    TEXT("'%s': SaveGame property '%s' holds an object/interface/delegate reference ('%s') and cannot be part of a rollback snapshot - it serializes as a per-instance path name, which differs between peers. The property is EXCLUDED from rollback state; store a stable id instead."),
                    *Owner->GetName(), *It->GetName(), *OffendingPath);
                ensureMsgf(false, TEXT("RollbackCore: unsupported SaveGame property '%s' on '%s' (see log)."), *It->GetName(), *Owner->GetName());
                continue;
            }

            TrackedProperties.Add(*It);
        }
    }

    if (UWorld* World = GetWorld())
    {
        if (URollbackManager* Manager = World->GetSubsystem<URollbackManager>())
        {
            Manager->RegisterEntity(this);
        }
    }
}

void URollbackStateComponent::RollbackTick(float DeltaTime, int32 Frame, bool bIsReplay)
{
    FRollbackInput InputToUse;

    if (const FRollbackInput* BufferedInput = InputBuffer.Find(Frame))
    {
        InputToUse = *BufferedInput;
    }
    else if (bIsReplay)
    {
        // FORK: a replayed frame with no recorded input must NOT sample the
        // controller. The old code fell through to GetRollbackInput() here, baking
        // whatever the stick happened to be doing *now* into a frame that already
        // happened - so the replay produced a different past than the one it was
        // correcting, and the remote peer (sampling its own device) produced a third.
        // Repeat the last input we actually knew about, which is the standard
        // rollback prediction, and record it so a second replay over the same range
        // reproduces the first one exactly.
        if (!FindLastKnownInput(Frame, InputToUse))
        {
            InputToUse = FRollbackInput();
        }
        BufferInputForFrame(Frame, InputToUse);
    }
    else
    {
        // Simulating a brand new frame: the only place live input may be read.
        if (AActor* Owner = GetOwner())
        {
            if (IRollbackInputProvider* InputProvider = Cast<IRollbackInputProvider>(Owner))
            {
                InputProvider->GetRollbackInput(CurrentLocalInput);
            }
        }

        CurrentLocalInput.Quantize();
        InputToUse = CurrentLocalInput;
        BufferInputForFrame(Frame, InputToUse); // Record local prediction
    }

    OnRollbackTick(DeltaTime, Frame, InputToUse);
    OnRollbackTickDelegate.Broadcast(DeltaTime, Frame, InputToUse);
}

void URollbackStateComponent::InjectInputForFrame(int32 Frame, FRollbackInput Input)
{
    BufferInputForFrame(Frame, Input);
}

void URollbackStateComponent::BufferInputForFrame(int32 Frame, FRollbackInput Input)
{
    // FORK: quantize on the way in, so the value the local simulation consumes is
    // bit-identical to the one the transport can carry. See FRollbackInput.
    Input.Quantize();

    InputBuffer.Add(Frame, Input);
    NewestBufferedInputFrame = FMath::Max(NewestBufferedInputFrame, Frame);

    // FORK: evict everything outside the window instead of one exact key. The old
    // code removed exactly Frame - MaxBufferSize*2; whenever that frame was never
    // buffered (packet loss, a late injection for an older frame, a rollback that
    // re-added history) nothing was evicted at all and the map grew for the whole
    // match. The window is anchored to the newest frame ever buffered so a late
    // injection for an old frame cannot drag the cutoff backwards.
    const int32 InputWindowFrames = FMath::Max(1, MaxBufferSize * 2);
    if (InputBuffer.Num() > InputWindowFrames)
    {
        const int32 OldestKeptFrame = NewestBufferedInputFrame - InputWindowFrames;
        for (auto It = InputBuffer.CreateIterator(); It; ++It)
        {
            if (It.Key() < OldestKeptFrame)
            {
                It.RemoveCurrent();
            }
        }
    }
}

bool URollbackStateComponent::FindLastKnownInput(int32 BeforeFrame, FRollbackInput& OutInput) const
{
    // Search backwards only. Reaching forward would pull an input from a frame that,
    // from the replayed frame's point of view, has not happened yet.
    const int32 OldestSearchFrame = BeforeFrame - FMath::Max(1, MaxBufferSize * 2);
    for (int32 SearchFrame = BeforeFrame - 1; SearchFrame >= OldestSearchFrame; --SearchFrame)
    {
        if (const FRollbackInput* FoundInput = InputBuffer.Find(SearchFrame))
        {
            OutInput = *FoundInput;
            return true;
        }
    }
    return false;
}

FRollbackInput URollbackStateComponent::GetInputForFrame(int32 Frame) const
{
    if (const FRollbackInput* FoundInput = InputBuffer.Find(Frame))
    {
        return *FoundInput;
    }
    return FRollbackInput();
}

void URollbackStateComponent::SaveRollbackState(int32 Frame)
{
    AActor* Owner = GetOwner();
    if (!Owner) return;

    const double SerializeStart = FPlatformTime::Seconds();

    FRollbackFrameState NewState;
    NewState.Location = Owner->GetActorLocation();
    NewState.Rotation = Owner->GetActorQuat();
    NewState.Velocity = Owner->GetVelocity();

    SaveActorVariables(NewState.ActorData);
    LastSavedFrame = Frame;
    LastSavedByteCount = NewState.ActorData.Num();
    LastSavedChecksum = static_cast<int32>(NewState.ComputeChecksum());

    StateBuffer.Add(Frame, NewState);

    // FORK: evict the whole tail, not one exact key. Removing exactly
    // Frame - MaxBufferSize did nothing whenever that frame was absent (the buffer
    // starts sparse, and a rollback re-saves older frames), so the snapshot map -
    // the largest allocation in the system - grew without bound. During a replay the
    // cutoff follows the older frame being re-saved and therefore only ever keeps
    // MORE history; the last replayed frame re-tightens the window.
    if (StateBuffer.Num() > MaxBufferSize)
    {
        const int32 OldestKeptFrame = Frame - MaxBufferSize;
        for (auto It = StateBuffer.CreateIterator(); It; ++It)
        {
            if (It.Key() < OldestKeptFrame)
            {
                It.RemoveCurrent();
            }
        }
    }

    const double SerializeEnd = FPlatformTime::Seconds();
    const float SerializeMs = static_cast<float>((SerializeEnd - SerializeStart) * 1000.0);

    if (UWorld* World = GetWorld())
    {
        if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
        {
            Net->RecordSerializeTime(SerializeMs, NewState.ActorData.Num());
        }
    }
}

bool URollbackStateComponent::GetRollbackStateFingerprint(int32 Frame, uint32& OutFingerprint) const
{
    // FORK: the same transform-aware checksum the manager's rollback self-check uses,
    // now exposed through the interface so the cross-peer comparison can use it too.
    const FRollbackFrameState* State = StateBuffer.Find(Frame);
    if (!State)
    {
        return false;
    }
    OutFingerprint = State->ComputeChecksum();
    return true;
}

bool URollbackStateComponent::LoadRollbackState(int32 Frame)
{
    // FORK: reports whether the state really was restored. A missing snapshot (the
    // buffer only keeps MaxBufferSize frames) used to fall through silently and the
    // manager replayed on top of the present as if it had rewound.
    if (const FRollbackFrameState* State = StateBuffer.Find(Frame))
    {
        AActor* Owner = GetOwner();
        if (Owner)
        {
            // FORK: TeleportPhysics instead of the default ETeleportType::None. A
            // rollback is not movement: with None the engine treats the jump as
            // travel, keeps the physics body's stale velocity, and fires sweep and
            // overlap events along a trajectory that never happened - so a rollback
            // could trigger hits, and the body then resimulated from the wrong
            // velocity. bSweep is off for the same reason.
            Owner->SetActorLocationAndRotation(State->Location, State->Rotation, /*bSweep=*/false, nullptr, ETeleportType::TeleportPhysics);

            // FORK: Velocity was saved every frame and never restored, so any
            // velocity-driven state resumed the replay from whatever the
            // mispredicted frames had left behind.
            RestoreVelocity(*State);

            LoadActorVariables(State->ActorData);
            LastRestoredFrame = Frame;
            LastRestoredByteCount = State->ActorData.Num();
            LastRestoredChecksum = static_cast<int32>(State->ComputeChecksum());
            return true;
        }
    }
    return false;
}

void URollbackStateComponent::RestoreVelocity(const FRollbackFrameState& State)
{
    AActor* Owner = GetOwner();
    if (!Owner)
    {
        return;
    }

    // AActor::GetVelocity() reads from whichever of these the actor uses, so restoring
    // both keeps the saved and restored values symmetric.
    // NOTE: angular velocity is not part of FRollbackFrameState. A simulated body that
    // needs it is not fully restorable by this component.
    if (UPrimitiveComponent* RootPrimitive = Cast<UPrimitiveComponent>(Owner->GetRootComponent()))
    {
        if (RootPrimitive->IsSimulatingPhysics())
        {
            RootPrimitive->SetPhysicsLinearVelocity(State.Velocity);
        }
    }

    if (UMovementComponent* MovementComponent = Owner->FindComponentByClass<UMovementComponent>())
    {
        MovementComponent->Velocity = State.Velocity;
    }
}

void URollbackStateComponent::SaveActorVariables(TArray<uint8>& OutData)
{
    AActor* Owner = GetOwner();
    if (!Owner || TrackedProperties.Num() == 0) return;

    // FORK: bIsPersistent=false. These bytes never leave memory and are re-read within
    // the same process seconds later; the persistent path is the slower on-disk format
    // and drags versioning behaviour into a per-frame snapshot. Save and load must
    // agree on this flag or the snapshot will not read back.
    FMemoryWriter MemWriter(OutData, /*bIsPersistent=*/false);
    FObjectAndNameAsStringProxyArchive Ar(MemWriter, true);
    Ar.ArIsSaveGame = true;

    for (FProperty* Prop : TrackedProperties)
    {
        Prop->SerializeItem(FStructuredArchiveFromArchive(Ar).GetSlot(), Prop->ContainerPtrToValuePtr<void>(Owner));
    }
}

void URollbackStateComponent::LoadActorVariables(const TArray<uint8>& InData)
{
    AActor* Owner = GetOwner();
    if (!Owner || InData.Num() == 0 || TrackedProperties.Num() == 0) return;

    // FORK: must mirror SaveActorVariables - see the note there.
    FMemoryReader MemReader(InData, /*bIsPersistent=*/false);
    FObjectAndNameAsStringProxyArchive Ar(MemReader, true);
    Ar.ArIsSaveGame = true;

    for (FProperty* Prop : TrackedProperties)
    {
        Prop->SerializeItem(FStructuredArchiveFromArchive(Ar).GetSlot(), Prop->ContainerPtrToValuePtr<void>(Owner));
    }
}
