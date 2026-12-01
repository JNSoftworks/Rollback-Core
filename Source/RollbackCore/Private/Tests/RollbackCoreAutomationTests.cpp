// Copyright (c) 2026 GregOrigin. MIT Licensed - see LICENSE for details.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Updated for the forked RollbackTick signature; added coverage for the replay-input
// and snapshot-velocity fixes; PeerDisconnect now lets the listening peer read the
// join before asserting on it.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"

#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/World.h"
#include "HAL/PlatformProcess.h"
#include "Misc/ScopeExit.h"
#include "RollbackCoreSettings.h"
#include "RollbackDemoPawn.h"
#include "RollbackManager.h"
#include "RollbackNetSubsystem.h"
#include "RollbackStateComponent.h"
#include "RollbackTestEntity.h"

namespace RollbackCore::Tests
{
    UWorld* CreateTestWorld()
    {
        const FName WorldName = MakeUniqueObjectName(nullptr, UWorld::StaticClass(), NAME_None, EUniqueObjectNameOptions::GloballyUnique);
        FWorldContext& WorldContext = GEngine->CreateNewWorldContext(EWorldType::Game);
        UWorld* World = UWorld::CreateWorld(EWorldType::Game, false, WorldName, GetTransientPackage());
        check(World);
        World->AddToRoot();
        WorldContext.SetCurrentWorld(World);
        World->InitializeActorsForPlay(FURL());
        World->BeginPlay();
        return World;
    }

    void DestroyTestWorld(UWorld* World)
    {
        if (!World)
        {
            return;
        }

        World->EndPlay(EEndPlayReason::Quit);
        GEngine->DestroyWorldContext(World);
        World->RemoveFromRoot();
        World->DestroyWorld(false);
    }

    ARollbackDemoPawn* SpawnDemoPawn(UWorld* World, const FVector& Location)
    {
        FActorSpawnParameters SpawnParams;
        SpawnParams.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
        ARollbackDemoPawn* Pawn = World->SpawnActor<ARollbackDemoPawn>(Location, FRotator::ZeroRotator, SpawnParams);
        if (Pawn && !Pawn->HasActorBegunPlay())
        {
            Pawn->DispatchBeginPlay();
        }
        return Pawn;
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackStateSaveRestoreTest, "RollbackCore.State.SaveRestore", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackStateSaveRestoreTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    TestNotNull(TEXT("Demo pawn spawned"), Pawn);
    TestNotNull(TEXT("Demo pawn has rollback state component"), Pawn ? Pawn->StateComp : nullptr);
    if (!Pawn || !Pawn->StateComp)
    {
        return false;
    }

    FRollbackInput Input;
    Input.Axes = FVector(1.f, 0.f, 0.f);
    Pawn->StateComp->CurrentLocalInput = Input;
    Pawn->StateComp->RollbackTick(1.0f / 60.0f, 0, /*bIsReplay=*/false);
    Pawn->StateComp->SaveRollbackState(0);

    const FVector SavedLocation = Pawn->GetActorLocation();
    const FVector SavedVelocity = Pawn->SimulatedVelocity;

    Pawn->SetActorLocation(FVector(500.f, 500.f, 500.f), false, nullptr, ETeleportType::TeleportPhysics);
    Pawn->SimulatedVelocity = FVector(-9.f, -9.f, -9.f);
    Pawn->StateComp->LoadRollbackState(0);

    TestTrue(TEXT("Transform restored from rollback state"), Pawn->GetActorLocation().Equals(SavedLocation, KINDA_SMALL_NUMBER));
    TestTrue(TEXT("SaveGame velocity restored from rollback state"), Pawn->SimulatedVelocity.Equals(SavedVelocity, KINDA_SMALL_NUMBER));
    TestTrue(TEXT("State component tracked at least one SaveGame property"), Pawn->StateComp->GetTrackedPropertyCount() > 0);
    return true;
}

// FORK: guards the fix for replay reading live input. A replayed frame with no
// recorded input must repeat the last input it knew about, never whatever the local
// controller is doing at the moment of the replay.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackReplayIgnoresLiveInputTest, "RollbackCore.Rollback.ReplayIgnoresLiveInput", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackReplayIgnoresLiveInputTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    if (!Pawn || !Pawn->StateComp)
    {
        return false;
    }

    FRollbackInput HistoricalInput;
    HistoricalInput.Axes = FVector(1.f, 0.f, 0.f);
    Pawn->StateComp->CurrentLocalInput = HistoricalInput;
    Pawn->StateComp->RollbackTick(1.0f / 60.0f, 0, /*bIsReplay=*/false);

    // The player has since moved the stick. Frame 1 was never simulated, so it has no
    // recorded input - but replaying it must not see this.
    FRollbackInput PresentDayInput;
    PresentDayInput.Axes = FVector(0.f, -1.f, 0.f);
    Pawn->StateComp->CurrentLocalInput = PresentDayInput;
    Pawn->StateComp->RollbackTick(1.0f / 60.0f, 1, /*bIsReplay=*/true);

    TestTrue(TEXT("Replayed frame repeated the last known input"), Pawn->StateComp->GetInputForFrame(1) == HistoricalInput);
    TestTrue(TEXT("Replayed frame did not sample live input"), Pawn->StateComp->GetInputForFrame(1) != PresentDayInput);
    return true;
}

// FORK: input has to survive a float-width round trip unchanged, or every remote
// frame reads as a correction.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackInputQuantizationTest, "RollbackCore.Input.Quantization", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackInputQuantizationTest::RunTest(const FString& Parameters)
{
    FRollbackInput Input;
    Input.Axes = FVector(0.7071067811865476, -0.3333333333333333, 0.0);
    Input.Quantize();

    // Same narrowing the wire performs: quantized axes out as int16, back in as axes.
    const FIntVector Sent = Input.GetQuantizedAxes();
    FRollbackInput RoundTripped;
    RoundTripped.Buttons = Input.Buttons;
    RoundTripped.SetQuantizedAxes(FIntVector(
        static_cast<int16>(Sent.X),
        static_cast<int16>(Sent.Y),
        static_cast<int16>(Sent.Z)));

    TestTrue(TEXT("Quantized input survives the int16 wire round trip"), RoundTripped == Input);
    TestTrue(TEXT("Quantized axes are bit-identical after the round trip"), RoundTripped.Axes == Input.Axes);

    // The old float wire format could not carry a double axis unchanged; a quantized
    // one is exact in float, which is what stops the false rollbacks.
    TestTrue(TEXT("Quantized axis is exact in float"), static_cast<double>(static_cast<float>(Input.Axes.X)) == Input.Axes.X);

    RoundTripped.Quantize();
    TestTrue(TEXT("Quantize is idempotent"), RoundTripped == Input);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackLateInputCorrectionTest, "RollbackCore.Rollback.LateInputCorrection", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackLateInputCorrectionTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    URollbackManager* Manager = World->GetSubsystem<URollbackManager>();
    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    TestNotNull(TEXT("Rollback manager exists"), Manager);
    TestNotNull(TEXT("Demo pawn spawned"), Pawn);
    if (!Manager || !Pawn || !Pawn->StateComp)
    {
        return false;
    }

    for (int32 Frame = 0; Frame < 12; ++Frame)
    {
        Pawn->StateComp->CurrentLocalInput = FRollbackInput();
        Manager->AdvanceFrame();
    }

    const FVector PredictedLocation = Pawn->GetActorLocation();

    FRollbackInput LateInput;
    LateInput.Axes = FVector(0.f, 1.f, 0.f);
    Pawn->StateComp->InjectInputForFrame(4, LateInput);
    Manager->RollbackToFrame(4);

    TestEqual(TEXT("Rollback count incremented"), Manager->RollbackCount, 1);
    TestEqual(TEXT("Last rollback frame recorded"), Manager->LastRollbackFrame, 4);
    TestTrue(TEXT("Late input changed the resimulated location"), !Pawn->GetActorLocation().Equals(PredictedLocation, KINDA_SMALL_NUMBER));
    TestTrue(TEXT("Corrected input is stored"), Pawn->StateComp->GetInputForFrame(4) == LateInput);
    return true;
}

// FORK: guards the frame convention between SimulateFrame and RollbackToFrame. The
// snapshot stored under frame F has to be the state F's input is applied to, so
// that rolling back to F replays F exactly once. With nothing changed, a rollback
// must therefore put everything back exactly where it was - and the desync check,
// which compares each replayed frame against the original run, must see nothing.
//
// LateInputCorrection above cannot catch a frame being stepped twice: it only asks
// whether the location changed, and its pawn stands still on every other frame.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackUnchangedInputReplaysExactlyTest, "RollbackCore.Rollback.UnchangedInputReplaysExactly", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackUnchangedInputReplaysExactlyTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    URollbackManager* Manager = World->GetSubsystem<URollbackManager>();
    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    TestNotNull(TEXT("Rollback manager exists"), Manager);
    TestNotNull(TEXT("Demo pawn spawned"), Pawn);
    if (!Manager || !Pawn || !Pawn->StateComp)
    {
        return false;
    }

    // Moving on every frame: a frame stepped twice while standing still is invisible.
    for (int32 Frame = 0; Frame < 12; ++Frame)
    {
        FRollbackInput Input;
        Input.Axes = FVector(1.f, 0.f, 0.f);
        Pawn->StateComp->CurrentLocalInput = Input;
        Manager->AdvanceFrame();
    }

    const FVector LiveLocation = Pawn->GetActorLocation();

    // EarliestMismatchFrame = CurrentFrame: no input changed, so every replayed
    // frame is held to the original run's checksum.
    Manager->RollbackToFrame(4, Manager->CurrentFrame);
    TestTrue(FString::Printf(TEXT("Replaying unchanged input lands where the live run did (live %s, replayed %s)"),
        *LiveLocation.ToString(), *Pawn->GetActorLocation().ToString()), Pawn->GetActorLocation() == LiveLocation);
    TestEqual(TEXT("Replaying unchanged input reports no desync"), Manager->DesyncCount, 0);

    // Frame 0 is the edge case: there is no earlier frame to borrow a snapshot from.
    Manager->RollbackToFrame(0, Manager->CurrentFrame);
    TestTrue(FString::Printf(TEXT("Rolling back to frame 0 lands where the live run did (live %s, replayed %s)"),
        *LiveLocation.ToString(), *Pawn->GetActorLocation().ToString()), Pawn->GetActorLocation() == LiveLocation);
    TestEqual(TEXT("Rolling back to frame 0 reports no desync"), Manager->DesyncCount, 0);
    return true;
}

// FORK: the manager used to roll back as deep as it was asked, and to replay on top
// of the present when an entity could not restore the frame. These guard the two
// refusals: a rollback deeper than the limit, and an entity that cannot load.
namespace RollbackCore::Tests
{
    struct FEntityRig
    {
        UWorld* World = nullptr;
        URollbackManager* Manager = nullptr;
        URollbackTestEntity* A = nullptr;
        URollbackTestEntity* B = nullptr;
        URollbackTestDesyncListener* Listener = nullptr;
    };

    /** Two test entities (ids 0 and 1, so A loads before B) on a fresh manager, plus a desync listener. */
    bool MakeEntityRig(UWorld* World, FEntityRig& Rig)
    {
        Rig.World = World;
        Rig.Manager = World->GetSubsystem<URollbackManager>();
        if (!Rig.Manager)
        {
            return false;
        }

        Rig.A = NewObject<URollbackTestEntity>(GetTransientPackage());
        Rig.A->EntityId = 0;
        Rig.B = NewObject<URollbackTestEntity>(GetTransientPackage());
        Rig.B->EntityId = 1;
        Rig.Manager->RegisterEntity(Rig.A);
        Rig.Manager->RegisterEntity(Rig.B);

        Rig.Listener = NewObject<URollbackTestDesyncListener>(GetTransientPackage());
        Rig.Manager->OnDesyncDetected.AddDynamic(Rig.Listener, &URollbackTestDesyncListener::OnDesync);
        return true;
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackTooDeepIsCancelledTest, "RollbackCore.Rollback.TooDeepIsCancelled", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackTooDeepIsCancelledTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    RollbackCore::Tests::FEntityRig Rig;
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::MakeEntityRig(World, Rig)))
    {
        return false;
    }

    URollbackManager* Manager = Rig.Manager;
    Manager->MaxRollbackDepthOverride = 5;
    TestEqual(TEXT("The override wins over the settings"), Manager->GetEffectiveMaxRollbackDepth(), 5);

    for (int32 Frame = 0; Frame < 10; ++Frame)
    {
        Manager->AdvanceFrame();
    }

    // Frame 4 of 10 is 6 frames back: one more than the limit.
    const bool bRolledBack = Manager->RollbackToFrame(4);

    TestFalse(TEXT("A rollback deeper than the limit reports failure"), bRolledBack);
    TestEqual(TEXT("Nothing was replayed (entity A)"), Rig.A->ReplayTickCount, 0);
    TestEqual(TEXT("Nothing was replayed (entity B)"), Rig.B->ReplayTickCount, 0);
    TestEqual(TEXT("State is unchanged (entity A)"), Rig.A->Value, 10);
    TestEqual(TEXT("State is unchanged (entity B)"), Rig.B->Value, 10);
    TestEqual(TEXT("No entity was even asked to load (A)"), Rig.A->LoadedFrames.Num(), 0);
    TestEqual(TEXT("No entity was even asked to load (B)"), Rig.B->LoadedFrames.Num(), 0);
    TestEqual(TEXT("The frame counter is unchanged"), Manager->CurrentFrame, 10);
    TestFalse(TEXT("Not left replaying"), Manager->IsReplayingRollback());
    TestEqual(TEXT("No rollback is counted"), Manager->RollbackCount, 0);
    TestEqual(TEXT("The cancel is counted"), Manager->CancelledRollbackCount, 1);
    TestEqual(TEXT("The cancel reason is recorded"), Manager->LastCancelReason, FString(TEXT("RollbackTooDeep")));
    TestEqual(TEXT("The refused frame is recorded"), Manager->LastCancelledRollbackFrame, 4);
    TestEqual(TEXT("A desync is counted"), Manager->DesyncCount, 1);
    TestEqual(TEXT("The desync frame is the requested frame"), Manager->LastDesyncFrame, 4);
    TestEqual(TEXT("The desync event fired once"), Rig.Listener->EventCount, 1);
    TestEqual(TEXT("The desync event names the reason"), Rig.Listener->LastEntityName, FString(TEXT("RollbackTooDeep")));

    // Exactly at the limit still rolls back, and replays to the same present.
    const bool bAtLimit = Manager->RollbackToFrame(5);
    TestTrue(TEXT("A rollback exactly at the limit runs"), bAtLimit);
    TestEqual(TEXT("It replayed 5 frames (entity A)"), Rig.A->ReplayTickCount, 5);
    TestEqual(TEXT("Replaying unchanged state lands on the same present (entity A)"), Rig.A->Value, 10);
    TestEqual(TEXT("Replaying unchanged state lands on the same present (entity B)"), Rig.B->Value, 10);
    TestEqual(TEXT("The frame counter is unchanged by a rollback"), Manager->CurrentFrame, 10);
    TestEqual(TEXT("The rollback is counted"), Manager->RollbackCount, 1);
    TestEqual(TEXT("No further cancel"), Manager->CancelledRollbackCount, 1);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackSettingsDepthLimitTest, "RollbackCore.Rollback.SettingsDepthLimitApplies", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackSettingsDepthLimitTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    RollbackCore::Tests::FEntityRig Rig;
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::MakeEntityRig(World, Rig)))
    {
        return false;
    }

    // No override: the limit has to come from URollbackCoreSettings.
    URollbackManager* Manager = Rig.Manager;
    const int32 SettingsDepth = GetDefault<URollbackCoreSettings>()->MaxRollbackDepthFrames;
    TestEqual(TEXT("Without an override the settings value is the limit"), Manager->GetEffectiveMaxRollbackDepth(), SettingsDepth);
    if (SettingsDepth <= 0 || SettingsDepth > 100)
    {
        AddInfo(TEXT("Settings depth is 0 (unlimited) or very large; skipping the boundary check."));
        return true;
    }

    for (int32 Frame = 0; Frame < SettingsDepth + 3; ++Frame)
    {
        Manager->AdvanceFrame();
    }

    const int32 Present = Manager->CurrentFrame;
    TestFalse(TEXT("One frame past the settings limit is cancelled"), Manager->RollbackToFrame(Present - SettingsDepth - 1));
    TestTrue(TEXT("Exactly the settings limit runs"), Manager->RollbackToFrame(Present - SettingsDepth));
    TestEqual(TEXT("State is the present after the rollback that ran"), Rig.A->Value, Present);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackLoadFailureCancelsTest, "RollbackCore.Rollback.LoadFailureCancelsAndRestoresPresent", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackLoadFailureCancelsTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    RollbackCore::Tests::FEntityRig Rig;
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::MakeEntityRig(World, Rig)))
    {
        return false;
    }

    URollbackManager* Manager = Rig.Manager;
    for (int32 Frame = 0; Frame < 10; ++Frame)
    {
        Manager->AdvanceFrame();
    }

    // B loads second and refuses anything older than the present, so by the time it
    // refuses A has already been rewound to frame 4. The present itself (frame 10)
    // is still loadable, which is what undoing the attempt asks for.
    Rig.B->FailLoadsBelowFrame = 10;

    const bool bRolledBack = Manager->RollbackToFrame(4);

    TestFalse(TEXT("A rollback an entity cannot load reports failure"), bRolledBack);

    TestEqual(TEXT("A was rewound first, then put back (frames asked of A)"), Rig.A->LoadedFrames.Num(), 2);
    if (Rig.A->LoadedFrames.Num() == 2)
    {
        TestEqual(TEXT("A was first asked for the rollback frame"), Rig.A->LoadedFrames[0], 4);
        TestEqual(TEXT("A was then asked for the present"), Rig.A->LoadedFrames[1], 10);
    }
    TestEqual(TEXT("A is back in the present"), Rig.A->Value, 10);
    TestEqual(TEXT("B never moved"), Rig.B->Value, 10);
    TestEqual(TEXT("Nothing was replayed (A)"), Rig.A->ReplayTickCount, 0);
    TestEqual(TEXT("Nothing was replayed (B)"), Rig.B->ReplayTickCount, 0);
    TestEqual(TEXT("A was not simulated again"), Rig.A->TickCount, 10);
    TestEqual(TEXT("B was not simulated again"), Rig.B->TickCount, 10);
    TestEqual(TEXT("The frame counter is unchanged"), Manager->CurrentFrame, 10);
    TestFalse(TEXT("Not left replaying"), Manager->IsReplayingRollback());
    TestEqual(TEXT("No rollback is counted"), Manager->RollbackCount, 0);
    TestEqual(TEXT("The cancel is counted"), Manager->CancelledRollbackCount, 1);
    TestEqual(TEXT("The cancel names the entity that refused"), Manager->LastCancelReason, Rig.B->GetName());
    TestEqual(TEXT("A desync is counted"), Manager->DesyncCount, 1);
    TestEqual(TEXT("The desync event fired once"), Rig.Listener->EventCount, 1);
    TestEqual(TEXT("The desync event names the entity that refused"), Rig.Listener->LastEntityName, Rig.B->GetName());

    // The simulation carries on from the intact present.
    Manager->AdvanceFrame();
    TestEqual(TEXT("The next live frame continues from the present (A)"), Rig.A->Value, 11);
    TestEqual(TEXT("The next live frame continues from the present (B)"), Rig.B->Value, 11);
    TestEqual(TEXT("The frame counter advanced by one"), Manager->CurrentFrame, 11);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackWithinLimitStillWorksTest, "RollbackCore.Rollback.WithinLimitStillWorks", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackWithinLimitStillWorksTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    RollbackCore::Tests::FEntityRig Rig;
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::MakeEntityRig(World, Rig)))
    {
        return false;
    }

    URollbackManager* Manager = Rig.Manager;
    for (int32 Frame = 0; Frame < 8; ++Frame)
    {
        Manager->AdvanceFrame();
    }

    TestTrue(TEXT("A rollback within the limit runs"), Manager->RollbackToFrame(3));
    TestEqual(TEXT("Both entities were restored"), Manager->LastRollbackRestoredStates, 2);
    TestEqual(TEXT("5 frames were replayed (A)"), Rig.A->ReplayTickCount, 5);
    TestEqual(TEXT("5 frames were replayed (B)"), Rig.B->ReplayTickCount, 5);
    TestEqual(TEXT("Unchanged state replays to the same present (A)"), Rig.A->Value, 8);
    TestEqual(TEXT("Unchanged state replays to the same present (B)"), Rig.B->Value, 8);
    TestEqual(TEXT("The frame counter is unchanged"), Manager->CurrentFrame, 8);
    TestFalse(TEXT("Not left replaying"), Manager->IsReplayingRollback());
    TestEqual(TEXT("The rollback is counted"), Manager->RollbackCount, 1);
    TestEqual(TEXT("Nothing was cancelled"), Manager->CancelledRollbackCount, 0);
    TestEqual(TEXT("No desync"), Manager->DesyncCount, 0);
    TestEqual(TEXT("No desync event"), Rig.Listener->EventCount, 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackNetworkBufferApplyTest, "RollbackCore.Network.BufferApply", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackNetworkBufferApplyTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    URollbackNetSubsystem* NetSubsystem = World->GetSubsystem<URollbackNetSubsystem>();
    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    TestNotNull(TEXT("Rollback net subsystem exists"), NetSubsystem);
    TestNotNull(TEXT("Demo pawn spawned"), Pawn);
    if (!NetSubsystem || !Pawn || !Pawn->StateComp)
    {
        return false;
    }

    Pawn->StateComp->InjectInputForFrame(8, FRollbackInput());

    FRollbackInput AuthoritativeInput;
    AuthoritativeInput.Axes = FVector(1.f, 0.f, 0.f);
    NetSubsystem->BufferRemoteInputForRollback(2, 8, AuthoritativeInput);

    bool bChanged = false;
    int32 EarliestChangedFrame = -1;
    NetSubsystem->ApplyBufferedInputsToState(Pawn->StateComp, 2, 8, 8, bChanged, EarliestChangedFrame);

    TestTrue(TEXT("Buffered authoritative input changed prediction"), bChanged);
    TestEqual(TEXT("Earliest changed frame"), EarliestChangedFrame, 8);
    TestTrue(TEXT("Authoritative input injected into state component"), Pawn->StateComp->GetInputForFrame(8) == AuthoritativeInput);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackDebugHistoryScrubTest, "RollbackCore.Debug.HistoryScrub", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackDebugHistoryScrubTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    URollbackManager* Manager = World->GetSubsystem<URollbackManager>();
    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    TestNotNull(TEXT("Rollback manager exists"), Manager);
    TestNotNull(TEXT("Demo pawn spawned"), Pawn);
    if (!Manager || !Pawn || !Pawn->StateComp)
    {
        return false;
    }

    for (int32 Frame = 0; Frame < 8; ++Frame)
    {
        FRollbackInput Input;
        Input.Axes = FVector(Frame % 2 == 0 ? 1.0f : -1.0f, 0.0f, 0.0f);
        Pawn->StateComp->CurrentLocalInput = Input;
        Manager->AdvanceFrame();
    }

    const TArray<int32> AvailableFrames = Manager->GetAvailableDebugFrames();
    TestTrue(TEXT("Debug history contains saved frames"), AvailableFrames.Num() >= 8);
    TestEqual(TEXT("Oldest debug frame"), Manager->GetOldestAvailableDebugFrame(), 0);
    TestEqual(TEXT("Newest debug frame"), Manager->GetNewestAvailableDebugFrame(), 7);

    const TArray<FRollbackDebugFrameRecord> Records = Manager->GetDebugFrameRecords(3);
    TestTrue(TEXT("Scrub frame has records"), Records.Num() > 0);
    if (Records.Num() > 0)
    {
        TestEqual(TEXT("Record frame matches scrub frame"), Records[0].Frame, 3);
        TestTrue(TEXT("Record has a saved rollback state"), Records[0].bStateAvailable);
        TestTrue(TEXT("Record has a named entity"), !Records[0].EntityName.IsEmpty());
        TestTrue(TEXT("Record exposes saved byte count"), Records[0].SavedByteCount > 0);
        TestTrue(TEXT("Record exposes historical input"), FMath::IsNearlyEqual(Records[0].Input.Axes.X, -1.0));
    }

    TestTrue(TEXT("Exact scrub frame can be selected"), Manager->SetDebugScrubFrame(3));
    TestEqual(TEXT("Scrub frame recorded"), Manager->DebugScrubFrame, 3);
    TestTrue(TEXT("Scrub step can be applied"), Manager->StepDebugScrubFrame(2));
    TestEqual(TEXT("Scrub frame stepped"), Manager->DebugScrubFrame, 5);

    Manager->SetDebugScrubFollowLive(true);
    TestTrue(TEXT("Scrub can return to live follow mode"), Manager->bDebugScrubFollowsLive);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackUdpLoopbackSmokeTest, "RollbackCore.Network.UdpLoopbackSmoke", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackUdpLoopbackSmokeTest::RunTest(const FString& Parameters)
{
    UWorld* WorldA = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(WorldB);
        RollbackCore::Tests::DestroyTestWorld(WorldA);
    };

    URollbackNetSubsystem* NetA = WorldA->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* NetB = WorldB->GetSubsystem<URollbackNetSubsystem>();
    TestNotNull(TEXT("Rollback net subsystem A exists"), NetA);
    TestNotNull(TEXT("Rollback net subsystem B exists"), NetB);
    if (!NetA || !NetB)
    {
        return false;
    }

    const int32 BasePort = 23000 + FMath::RandRange(0, 2000);
    FRollbackTransportConfig ConfigA;
    ConfigA.LocalPort = BasePort;
    ConfigA.InputRedundancyFrames = 2;

    FRollbackTransportConfig ConfigB;
    ConfigB.LocalPort = BasePort + 1;
    ConfigB.InputRedundancyFrames = 2;

    FString Error;
    if (!TestTrue(TEXT("Peer B transport starts"), NetB->StartUdpPeer(ConfigB, Error)))
    {
        AddError(FString::Printf(TEXT("Peer B transport start error: %s"), *Error));
        return false;
    }
    Error.Reset();
    if (!TestTrue(TEXT("Peer A transport starts"), NetA->StartUdpPeer(ConfigA, Error)))
    {
        AddError(FString::Printf(TEXT("Peer A transport start error: %s"), *Error));
        return false;
    }
    Error.Reset();
    if (!TestTrue(TEXT("Peer B connects to peer A"), NetB->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error)))
    {
        AddError(FString::Printf(TEXT("Peer B connect error: %s"), *Error));
        return false;
    }
    Error.Reset();
    if (!TestTrue(TEXT("Peer A connects to peer B"), NetA->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error)))
    {
        AddError(FString::Printf(TEXT("Peer A connect error: %s"), *Error));
        return false;
    }

    FRollbackInput SentInput;
    SentInput.Axes = FVector(0.f, -1.f, 0.f);
    TestTrue(TEXT("Peer A input send succeeds"), NetA->SendInputFrame(2, 14, SentInput, true));

    FRollbackInput ReceivedInput;
    for (int32 Attempt = 0; Attempt < 30 && !NetB->ConsumeRemoteInput(2, 14, ReceivedInput); ++Attempt)
    {
        FPlatformProcess::Sleep(0.01f);
        NetA->FlushTransport();
        NetB->FlushTransport();
    }

    const FRollbackTransportStats StatsA = NetA->GetTransportStats();
    const FRollbackTransportStats StatsB = NetB->GetTransportStats();
    if (!NetB->ConsumeRemoteInput(2, 14, ReceivedInput))
    {
        AddError(FString::Printf(
            TEXT("UDP loopback diagnostics: A local=%s remote=%s sent=%d recv=%d lastSent=%d lastRecv=%d pending=%d; B local=%s remote=%s sent=%d recv=%d lastSent=%d lastRecv=%d pending=%d"),
            *NetA->GetLocalEndpointString(),
            *NetA->GetRemoteEndpointString(),
            StatsA.PacketsSent,
            StatsA.PacketsReceived,
            StatsA.LastSentSequence,
            StatsA.LastReceivedSequence,
            StatsA.PendingReliablePackets,
            *NetB->GetLocalEndpointString(),
            *NetB->GetRemoteEndpointString(),
            StatsB.PacketsSent,
            StatsB.PacketsReceived,
            StatsB.LastSentSequence,
            StatsB.LastReceivedSequence,
            StatsB.PendingReliablePackets));
    }

    TestTrue(TEXT("Peer B received UDP input"), NetB->ConsumeRemoteInput(2, 14, ReceivedInput));
    TestTrue(TEXT("Peer B input matches payload"), ReceivedInput == SentInput);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMultiPeerConnectTest, "RollbackCore.Network.MultiPeerConnect", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMultiPeerConnectTest::RunTest(const FString& Parameters)
{
    UWorld* WorldHost = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldP2 = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldP3 = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(WorldP3);
        RollbackCore::Tests::DestroyTestWorld(WorldP2);
        RollbackCore::Tests::DestroyTestWorld(WorldHost);
    };

    URollbackNetSubsystem* HostNet = WorldHost->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* P2Net = WorldP2->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* P3Net = WorldP3->GetSubsystem<URollbackNetSubsystem>();
    TestNotNull(TEXT("Host net exists"), HostNet);
    TestNotNull(TEXT("P2 net exists"), P2Net);
    TestNotNull(TEXT("P3 net exists"), P3Net);
    if (!HostNet || !P2Net || !P3Net)
    {
        return false;
    }

    const int32 BasePort = 26000 + FMath::RandRange(0, 1000);

    FRollbackTransportConfig HostConfig;
    HostConfig.LocalPort = BasePort;
    HostConfig.MaxPeers = 4;

    FRollbackTransportConfig P2Config;
    P2Config.LocalPort = BasePort + 1;
    P2Config.MaxPeers = 4;

    FRollbackTransportConfig P3Config;
    P3Config.LocalPort = BasePort + 2;
    P3Config.MaxPeers = 4;

    FString Error;
    TestTrue(TEXT("Host transport starts"), HostNet->StartUdpPeer(HostConfig, Error));
    Error.Reset();
    TestTrue(TEXT("P2 transport starts"), P2Net->StartUdpPeer(P2Config, Error));
    Error.Reset();
    TestTrue(TEXT("P3 transport starts"), P3Net->StartUdpPeer(P3Config, Error));
    Error.Reset();

    TestTrue(TEXT("P2 connects to host"), P2Net->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));
    Error.Reset();
    TestTrue(TEXT("P3 connects to host"), P3Net->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));
    Error.Reset();
    TestTrue(TEXT("Host connects to P2"), HostNet->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error));
    Error.Reset();
    TestTrue(TEXT("Host connects to P3"), HostNet->ConnectToPeer(3, TEXT("127.0.0.1"), BasePort + 2, Error));

    TestEqual(TEXT("Host has 2 connected peers"), HostNet->GetConnectedPeerIds().Num(), 2);

    FRollbackInput InputFromP2;
    InputFromP2.Axes = FVector(1.f, 2.f, 3.f);
    P2Net->SendInputFrame(2, 5, InputFromP2, true);

    FRollbackInput InputFromP3;
    InputFromP3.Axes = FVector(4.f, 5.f, 6.f);
    P3Net->SendInputFrame(3, 5, InputFromP3, true);

    for (int32 Attempt = 0; Attempt < 30; ++Attempt)
    {
        HostNet->FlushTransport();
        P2Net->FlushTransport();
        P3Net->FlushTransport();
        FPlatformProcess::Sleep(0.01f);
    }

    FRollbackInput ReceivedP2, ReceivedP3;
    const bool bGotP2 = HostNet->ConsumeRemoteInput(2, 5, ReceivedP2);
    const bool bGotP3 = HostNet->ConsumeRemoteInput(3, 5, ReceivedP3);

    TestTrue(TEXT("Host received P2 input"), bGotP2);
    TestTrue(TEXT("Host received P3 input"), bGotP3);
    if (bGotP2)
    {
        TestTrue(TEXT("P2 input matches"), ReceivedP2 == InputFromP2);
    }
    if (bGotP3)
    {
        TestTrue(TEXT("P3 input matches"), ReceivedP3 == InputFromP3);
    }

    HostNet->DisconnectPeer(3);
    TestEqual(TEXT("Host has 1 peer after disconnect"), HostNet->GetConnectedPeerIds().Num(), 1);
    return true;
}

// FORK: the join is asynchronous on the listening side. ConnectToPeer registers A
// on B's side at once and sends A a reliable Hello, but A only learns about B when
// it reads that Hello off its own socket (ProcessIncomingPayload accepts the first
// unknown sender). Upstream asserted right after ConnectToPeer without ever letting
// A pump its socket, so the test failed on every run - and its timeout half passed
// vacuously, because A never had a peer to lose.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackPeerDisconnectTest, "RollbackCore.Network.PeerDisconnect", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackPeerDisconnectTest::RunTest(const FString& Parameters)
{
    UWorld* WorldA = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(WorldB);
        RollbackCore::Tests::DestroyTestWorld(WorldA);
    };

    URollbackNetSubsystem* NetA = WorldA->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* NetB = WorldB->GetSubsystem<URollbackNetSubsystem>();
    if (!NetA || !NetB)
    {
        return false;
    }

    const int32 BasePort = 27000 + FMath::RandRange(0, 1000);
    FRollbackTransportConfig ConfigA;
    ConfigA.LocalPort = BasePort;
    ConfigA.PeerTimeoutSeconds = 1.0f;
    ConfigA.HeartbeatIntervalSeconds = 0.2f;

    FRollbackTransportConfig ConfigB;
    ConfigB.LocalPort = BasePort + 1;

    FString Error;
    TestTrue(TEXT("A transport starts"), NetA->StartUdpPeer(ConfigA, Error));
    Error.Reset();
    TestTrue(TEXT("B transport starts"), NetB->StartUdpPeer(ConfigB, Error));
    Error.Reset();
    TestTrue(TEXT("B connects to A"), NetB->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));

    // Same pumping as UdpLoopbackSmoke: give A the chance to read B's Hello.
    for (int32 Attempt = 0; Attempt < 30 && !NetA->IsConnectedToPeer(); ++Attempt)
    {
        FPlatformProcess::Sleep(0.01f);
        NetA->FlushTransport();
        NetB->FlushTransport();
    }

    // Everything below only means something if A actually had B to lose.
    if (!TestTrue(TEXT("A is connected after B joins"), NetA->IsConnectedToPeer()))
    {
        return false;
    }

    NetB->StopTransport();

    for (int32 i = 0; i < 120 && NetA->IsConnectedToPeer(); ++i)
    {
        NetA->FlushTransport();
        FPlatformProcess::Sleep(0.025f);
    }

    TestFalse(TEXT("A detects B timeout after stop"), NetA->IsConnectedToPeer());
    return true;
}

// FORK: two local players sending alternately through ONE subsystem (two fighters on
// one PC, or a human plus a bot). The history of sent inputs used to be keyed by frame
// only, so the second player overwrote the first and the redundant frames of every
// packet carried one player's id with the other player's input. Under packet loss the
// receiver has to end with the right input for every (player, frame), including the
// frames it only got through redundancy.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackPerPlayerRedundancyTest, "RollbackCore.Network.PerPlayerRedundancy", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackPerPlayerRedundancyTest::RunTest(const FString& Parameters)
{
    UWorld* WorldA = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(WorldB);
        RollbackCore::Tests::DestroyTestWorld(WorldA);
    };

    URollbackNetSubsystem* NetA = WorldA->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* NetB = WorldB->GetSubsystem<URollbackNetSubsystem>();
    if (!TestNotNull(TEXT("Net A exists"), NetA) || !TestNotNull(TEXT("Net B exists"), NetB))
    {
        return false;
    }

    const int32 BasePort = 29000 + FMath::RandRange(0, 800);
    FRollbackTransportConfig ConfigA;
    ConfigA.LocalPort = BasePort;
    ConfigA.InputRedundancyFrames = 8;
    // Seeded simulator (see PacketSimulationSeed): the same packets drop every run.
    ConfigA.bEnablePacketLossSimulation = true;
    ConfigA.SimulatedOutgoingPacketLossPercent = 30.0f;

    FRollbackTransportConfig ConfigB;
    ConfigB.LocalPort = BasePort + 1;

    FString Error;
    TestTrue(TEXT("B transport starts"), NetB->StartUdpPeer(ConfigB, Error));
    Error.Reset();
    TestTrue(TEXT("A transport starts"), NetA->StartUdpPeer(ConfigA, Error));
    Error.Reset();
    TestTrue(TEXT("B connects to A"), NetB->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));
    Error.Reset();
    TestTrue(TEXT("A connects to B"), NetA->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error));

    // Distinct, recognisable input per (player, frame).
    auto MakeInput = [](int32 PlayerId, int32 Frame)
    {
        FRollbackInput Input;
        Input.Buttons = PlayerId * 1000 + Frame;
        return Input;
    };

    constexpr int32 NumFrames = 60;
    for (int32 Frame = 0; Frame < NumFrames; ++Frame)
    {
        NetA->SendInputFrame(1, Frame, MakeInput(1, Frame), false);
        NetA->SendInputFrame(2, Frame, MakeInput(2, Frame), false);
        NetA->FlushTransport();
        NetB->FlushTransport();
    }
    for (int32 Attempt = 0; Attempt < 20; ++Attempt)
    {
        FPlatformProcess::Sleep(0.01f);
        NetA->FlushTransport();
        NetB->FlushTransport();
    }

    TestTrue(TEXT("The simulator really dropped packets"), NetA->GetTransportStats().PacketsDroppedBySimulation > 0);

    // The last frames only travel in a handful of packets, so only the frames that
    // have a full redundancy window behind them are required to be present. Every
    // frame that IS present must be exactly the right player's input.
    int32 WrongCount = 0;
    int32 MissingCount = 0;
    for (int32 PlayerId = 1; PlayerId <= 2; ++PlayerId)
    {
        for (int32 Frame = 0; Frame < NumFrames; ++Frame)
        {
            FRollbackInput Received;
            if (!NetB->ConsumeRemoteInput(PlayerId, Frame, Received))
            {
                if (Frame < NumFrames - 10)
                {
                    ++MissingCount;
                }
                continue;
            }
            if (Received != MakeInput(PlayerId, Frame))
            {
                ++WrongCount;
            }
        }
    }

    TestEqual(TEXT("No frame carries the other player's input"), WrongCount, 0);
    TestEqual(TEXT("Every frame is recovered, through redundancy if its own packet was dropped"), MissingCount, 0);
    TestEqual(TEXT("Legitimate packets are never counted as foreign"), NetB->GetTransportStats().RejectedForeignPlayerPackets, 0);
    return true;
}

namespace RollbackCore::Tests
{
    // Shared body of the burst-loss tests. A sends player 1 (one frame per flush) to B;
    // from BurstStartFrame, the next BurstPackets packets A puts on the wire are lost.
    // OutMaxInputPacketBytes is the largest single input packet A sent (bytes on the wire).
    static void RunBurstLossScenario(FAutomationTestBase& Test, int32 MaxResendFrames, int32 BurstPackets, int32& OutDropped, int32& OutResent, int32& OutContiguous, int32& OutMaxInputPacketBytes, int32& OutMissing, int32& OutWrong)
    {
        constexpr int32 BurstStartFrame = 20;
        constexpr int32 CheckedFrames = 80;
        constexpr int32 SentFrames = 90; // extra frames past the checked range

        UWorld* WorldA = CreateTestWorld();
        UWorld* WorldB = CreateTestWorld();
        ON_SCOPE_EXIT
        {
            DestroyTestWorld(WorldB);
            DestroyTestWorld(WorldA);
        };

        URollbackNetSubsystem* NetA = WorldA->GetSubsystem<URollbackNetSubsystem>();
        URollbackNetSubsystem* NetB = WorldB->GetSubsystem<URollbackNetSubsystem>();
        if (!Test.TestNotNull(TEXT("Net A exists"), NetA) || !Test.TestNotNull(TEXT("Net B exists"), NetB))
        {
            return;
        }

        const int32 BasePort = 29000 + FMath::RandRange(0, 800);
        FRollbackTransportConfig ConfigA;
        ConfigA.LocalPort = BasePort;
        ConfigA.InputRedundancyFrames = 8;
        ConfigA.MaxResendFrames = MaxResendFrames;
        // No random loss: the only packets lost are the ones SimulateOutgoingBurstLoss names.
        FRollbackTransportConfig ConfigB;
        ConfigB.LocalPort = BasePort + 1;

        FString Error;
        Test.TestTrue(TEXT("B transport starts"), NetB->StartUdpPeer(ConfigB, Error));
        Error.Reset();
        Test.TestTrue(TEXT("A transport starts"), NetA->StartUdpPeer(ConfigA, Error));
        Error.Reset();
        Test.TestTrue(TEXT("B connects to A"), NetB->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));
        Error.Reset();
        Test.TestTrue(TEXT("A connects to B"), NetA->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error));

        auto MakeInput = [](int32 Frame)
        {
            FRollbackInput Input;
            Input.Buttons = 5000 + Frame;
            return Input;
        };

        OutMaxInputPacketBytes = 0;
        for (int32 Frame = 0; Frame < SentFrames; ++Frame)
        {
            if (Frame == BurstStartFrame)
            {
                NetA->SimulateOutgoingBurstLoss(BurstPackets);
            }

            const int32 BytesBefore = NetA->GetTransportStats().BytesSent;
            NetA->SendInputFrame(1, Frame, MakeInput(Frame), false);
            OutMaxInputPacketBytes = FMath::Max(OutMaxInputPacketBytes, NetA->GetTransportStats().BytesSent - BytesBefore);

            NetA->FlushTransport();
            NetB->FlushTransport();
        }
        for (int32 Attempt = 0; Attempt < 10; ++Attempt)
        {
            FPlatformProcess::Sleep(0.01f);
            NetA->FlushTransport();
            NetB->FlushTransport();
        }

        OutMissing = 0;
        OutWrong = 0;
        for (int32 Frame = 0; Frame < CheckedFrames; ++Frame)
        {
            FRollbackInput Received;
            if (!NetB->ConsumeRemoteInput(1, Frame, Received))
            {
                ++OutMissing;
            }
            else if (Received != MakeInput(Frame))
            {
                ++OutWrong;
            }
        }

        OutDropped = NetA->GetTransportStats().PacketsDroppedBySimulation;
        OutResent = NetA->GetTransportStats().InputFramesResent;
        OutContiguous = NetB->GetContiguousRemoteFrame(1);
    }
}

// FORK: a burst of lost input packets LONGER than InputRedundancyFrames. With the old
// fixed window of 8 redundant frames, a 15-packet burst starting at frame 20 lost the
// inputs of frames 20..26 forever (every later packet only reached 8 frames back): the
// receiver kept its prediction for them and the two simulations diverged silently.
// Now B confirms its contiguous frame in every packet and A re-sends from there.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackBurstLossResendTest, "RollbackCore.Network.BurstLossResend", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackBurstLossResendTest::RunTest(const FString& Parameters)
{
    int32 Dropped = 0, Resent = 0, Contiguous = 0, MaxBytes = 0, Missing = 0, Wrong = 0;
    RollbackCore::Tests::RunBurstLossScenario(*this, 32, 15, Dropped, Resent, Contiguous, MaxBytes, Missing, Wrong);

    // Exactly the 15 packets of the burst: A sends nothing else in this scenario (the
    // acks it owes B for B's hello go out before frame 20, and B's packets are not
    // simulated here).
    TestEqual(TEXT("Exactly the burst was dropped"), Dropped, 15);
    TestEqual(TEXT("No frame 0..79 is missing on B"), Missing, 0);
    TestEqual(TEXT("No frame 0..79 differs from what A sent"), Wrong, 0);
    TestTrue(TEXT("B's contiguous frame for player 1 reaches 79"), Contiguous >= 79);
    TestTrue(TEXT("The resend path really ran"), Resent > 0);
    return true;
}

// FORK: the per-packet cap. With MaxResendFrames = 10 and a 25-packet burst the hole
// is filled oldest-first over several packets, and no input packet carries more than
// 10 entries (18-byte header + 10 x 18-byte entries + the 1-byte empty ack block).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackResendRespectsCapTest, "RollbackCore.Network.ResendRespectsCap", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackResendRespectsCapTest::RunTest(const FString& Parameters)
{
    int32 Dropped = 0, Resent = 0, Contiguous = 0, MaxBytes = 0, Missing = 0, Wrong = 0;
    RollbackCore::Tests::RunBurstLossScenario(*this, 10, 25, Dropped, Resent, Contiguous, MaxBytes, Missing, Wrong);

    TestEqual(TEXT("Exactly the burst was dropped"), Dropped, 25);
    TestEqual(TEXT("No frame 0..79 is missing on B"), Missing, 0);
    TestEqual(TEXT("No frame 0..79 differs from what A sent"), Wrong, 0);
    TestTrue(TEXT("B's contiguous frame for player 1 reaches 79"), Contiguous >= 79);
    TestTrue(TEXT("The resend path really ran"), Resent > 0);
    TestTrue(TEXT("No input packet is larger than 10 entries"), MaxBytes <= 18 + 10 * 18 + 1);
    return true;
}

// FORK: the receiver used to accept any player id from any peer. A peer now only
// gets the ids it owns: never one of our own local players, and never one another
// peer already sent for.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackForeignPlayerRejectedTest, "RollbackCore.Network.ForeignPlayerRejected", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackForeignPlayerRejectedTest::RunTest(const FString& Parameters)
{
    UWorld* WorldA = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldB = RollbackCore::Tests::CreateTestWorld();
    UWorld* WorldC = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(WorldC);
        RollbackCore::Tests::DestroyTestWorld(WorldB);
        RollbackCore::Tests::DestroyTestWorld(WorldA);
    };

    URollbackNetSubsystem* NetA = WorldA->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* NetB = WorldB->GetSubsystem<URollbackNetSubsystem>();
    URollbackNetSubsystem* NetC = WorldC->GetSubsystem<URollbackNetSubsystem>();
    if (!NetA || !NetB || !NetC)
    {
        return false;
    }

    const int32 BasePort = 30000 + FMath::RandRange(0, 800);
    FRollbackTransportConfig ConfigA;
    ConfigA.LocalPort = BasePort;
    FRollbackTransportConfig ConfigB;
    ConfigB.LocalPort = BasePort + 1;
    FRollbackTransportConfig ConfigC;
    ConfigC.LocalPort = BasePort + 2;

    FString Error;
    TestTrue(TEXT("A starts"), NetA->StartUdpPeer(ConfigA, Error));
    Error.Reset();
    TestTrue(TEXT("B starts"), NetB->StartUdpPeer(ConfigB, Error));
    Error.Reset();
    TestTrue(TEXT("C starts"), NetC->StartUdpPeer(ConfigC, Error));
    Error.Reset();
    TestTrue(TEXT("A connects to B"), NetA->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error));
    Error.Reset();
    TestTrue(TEXT("C connects to B"), NetC->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error));
    Error.Reset();
    TestTrue(TEXT("B connects to A"), NetB->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));
    Error.Reset();
    TestTrue(TEXT("B connects to C"), NetB->ConnectToPeer(3, TEXT("127.0.0.1"), BasePort + 2, Error));

    auto Pump = [&]()
    {
        for (int32 Attempt = 0; Attempt < 15; ++Attempt)
        {
            FPlatformProcess::Sleep(0.01f);
            NetA->FlushTransport();
            NetB->FlushTransport();
            NetC->FlushTransport();
        }
    };

    FRollbackInput FromB;
    FromB.Buttons = 90;
    FRollbackInput FromA;
    FromA.Buttons = 70;
    FRollbackInput FromC;
    FromC.Buttons = 71;
    FRollbackInput Forged;
    Forged.Buttons = 91;

    // B owns player 9 locally.
    NetB->SendInputFrame(9, 1, FromB, false);
    Pump();

    // A legitimately sends player 7 and becomes its owner on B.
    NetA->SendInputFrame(7, 5, FromA, false);
    Pump();
    FRollbackInput Received;
    TestTrue(TEXT("B accepts player 7 from A"), NetB->ConsumeRemoteInput(7, 5, Received));
    TestTrue(TEXT("Player 7 from A has A's input"), Received == FromA);
    TestEqual(TEXT("Nothing rejected yet"), NetB->GetTransportStats().RejectedForeignPlayerPackets, 0);

    // C claims player 7 too (a frame A also sent, and a new one): both rejected.
    NetC->SendInputFrame(7, 5, FromC, false);
    NetC->SendInputFrame(7, 6, FromC, false);
    Pump();
    const bool bFrame5Kept = NetB->ConsumeRemoteInput(7, 5, Received) && Received == FromA;
    TestTrue(TEXT("Player 7 frame 5 keeps the input from A"), bFrame5Kept);
    TestFalse(TEXT("Player 7 frame 6 from C is not stored"), NetB->ConsumeRemoteInput(7, 6, Received));
    const int32 RejectedAfterC = NetB->GetTransportStats().RejectedForeignPlayerPackets;
    TestTrue(TEXT("C's packets are counted as rejected"), RejectedAfterC >= 2);

    // A claims player 9, which is B's own local player: rejected, never stored.
    NetA->SendInputFrame(9, 5, Forged, false);
    Pump();
    TestFalse(TEXT("B does not store a remote input for its own local player"), NetB->ConsumeRemoteInput(9, 5, Received));
    TestTrue(TEXT("The claim on B's own player is counted too"), NetB->GetTransportStats().RejectedForeignPlayerPackets > RejectedAfterC);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackPerformanceStatsTest, "RollbackCore.Performance.Stats", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackPerformanceStatsTest::RunTest(const FString& Parameters)
{
    UWorld* World = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };

    URollbackManager* Manager = World->GetSubsystem<URollbackManager>();
    URollbackNetSubsystem* NetSubsystem = World->GetSubsystem<URollbackNetSubsystem>();
    ARollbackDemoPawn* Pawn = RollbackCore::Tests::SpawnDemoPawn(World, FVector::ZeroVector);
    TestNotNull(TEXT("Manager exists"), Manager);
    TestNotNull(TEXT("Net subsystem exists"), NetSubsystem);
    if (!Manager || !NetSubsystem || !Pawn || !Pawn->StateComp)
    {
        return false;
    }

    for (int32 Frame = 0; Frame < 30; ++Frame)
    {
        FRollbackInput Input;
        Input.Axes = FVector(1.f, 0.f, 0.f);
        Pawn->StateComp->CurrentLocalInput = Input;
        Manager->AdvanceFrame();
    }

    const FRollbackPerformanceStats Perf = NetSubsystem->GetPerformanceStats();

    TestTrue(TEXT("Frames simulated > 0"), Perf.FramesSimulated > 0);
    TestTrue(TEXT("Avg simulation time >= 0"), Perf.AvgSimulationTimeMs >= 0.0f);
    TestTrue(TEXT("Avg state snapshot bytes >= 0"), Perf.AvgStateSnapshotBytes >= 0.0f);
    TestTrue(TEXT("Registered entity count is 1"), Perf.RegisteredEntityCount == 1);

    // This test rolls back 25 frames to read the depth stat; the default limit
    // (12) would cancel it, so the manager is told to allow it.
    Manager->MaxRollbackDepthOverride = 30;
    Pawn->StateComp->InjectInputForFrame(5, FRollbackInput());
    Manager->RollbackToFrame(5, 10);

    const FRollbackPerformanceStats PerfAfterRollback = NetSubsystem->GetPerformanceStats();
    TestTrue(TEXT("Rollback recorded"), PerfAfterRollback.TotalRollbackCount > 0);
    TestTrue(TEXT("Max rollback depth tracked"), PerfAfterRollback.MaxRollbackDepthFrames > 0);
    return true;
}

// FORK: cross-peer state fingerprint. Two worlds over loopback UDP, each with one
// identical test entity, comparing every few frames.
namespace RollbackCore::Tests
{
    struct FFingerprintRig
    {
        UWorld* WorldA = nullptr;
        UWorld* WorldB = nullptr;
        URollbackManager* ManagerA = nullptr;
        URollbackManager* ManagerB = nullptr;
        URollbackNetSubsystem* NetA = nullptr;
        URollbackNetSubsystem* NetB = nullptr;
        URollbackTestEntity* EntityA = nullptr;
        URollbackTestEntity* EntityB = nullptr;
        URollbackTestDesyncListener* ListenerA = nullptr;
        URollbackTestDesyncListener* ListenerB = nullptr;
    };

    bool SetupFingerprintRig(FAutomationTestBase& Test, FFingerprintRig& Rig, int32 Interval)
    {
        Rig.ManagerA = Rig.WorldA->GetSubsystem<URollbackManager>();
        Rig.ManagerB = Rig.WorldB->GetSubsystem<URollbackManager>();
        Rig.NetA = Rig.WorldA->GetSubsystem<URollbackNetSubsystem>();
        Rig.NetB = Rig.WorldB->GetSubsystem<URollbackNetSubsystem>();
        if (!Rig.ManagerA || !Rig.ManagerB || !Rig.NetA || !Rig.NetB)
        {
            return false;
        }

        Rig.EntityA = NewObject<URollbackTestEntity>(GetTransientPackage());
        Rig.EntityB = NewObject<URollbackTestEntity>(GetTransientPackage());
        Rig.EntityA->EntityId = 0;
        Rig.EntityB->EntityId = 0;
        Rig.ManagerA->RegisterEntity(Rig.EntityA);
        Rig.ManagerB->RegisterEntity(Rig.EntityB);
        Rig.ManagerA->StateFingerprintIntervalFrames = Interval;
        Rig.ManagerB->StateFingerprintIntervalFrames = Interval;

        Rig.ListenerA = NewObject<URollbackTestDesyncListener>(GetTransientPackage());
        Rig.ListenerB = NewObject<URollbackTestDesyncListener>(GetTransientPackage());
        Rig.ManagerA->OnDesyncDetected.AddDynamic(Rig.ListenerA, &URollbackTestDesyncListener::OnDesync);
        Rig.ManagerB->OnDesyncDetected.AddDynamic(Rig.ListenerB, &URollbackTestDesyncListener::OnDesync);

        const int32 BasePort = 29000 + FMath::RandRange(0, 800);
        FRollbackTransportConfig ConfigA;
        ConfigA.LocalPort = BasePort;
        FRollbackTransportConfig ConfigB;
        ConfigB.LocalPort = BasePort + 1;

        FString Error;
        Test.TestTrue(TEXT("B transport starts"), Rig.NetB->StartUdpPeer(ConfigB, Error));
        Error.Reset();
        Test.TestTrue(TEXT("A transport starts"), Rig.NetA->StartUdpPeer(ConfigA, Error));
        Error.Reset();
        Test.TestTrue(TEXT("B connects to A"), Rig.NetB->ConnectToPeer(1, TEXT("127.0.0.1"), BasePort, Error));
        Error.Reset();
        Test.TestTrue(TEXT("A connects to B"), Rig.NetA->ConnectToPeer(2, TEXT("127.0.0.1"), BasePort + 1, Error));
        return true;
    }

    /** Advances both managers in lockstep and pumps the transports after every frame. BeforeFrame(Frame) may perturb state. */
    void RunFingerprintFrames(FFingerprintRig& Rig, int32 FirstFrame, int32 LastFrameExclusive, TFunction<void(int32)> BeforeFrame = nullptr)
    {
        for (int32 Frame = FirstFrame; Frame < LastFrameExclusive; ++Frame)
        {
            if (BeforeFrame)
            {
                BeforeFrame(Frame);
            }
            Rig.ManagerA->AdvanceFrame();
            Rig.ManagerB->AdvanceFrame();
            Rig.NetA->FlushTransport();
            Rig.NetB->FlushTransport();
            FPlatformProcess::Sleep(0.002f);
            Rig.NetA->FlushTransport();
            Rig.NetB->FlushTransport();
        }
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackFingerprintMatchTest, "RollbackCore.Desync.FingerprintMatch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackFingerprintMatchTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FFingerprintRig Rig;
    Rig.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldA);
    };

    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupFingerprintRig(*this, Rig, 5)))
    {
        return false;
    }

    RollbackCore::Tests::RunFingerprintFrames(Rig, 0, 40);

    TestTrue(TEXT("A sent fingerprints"), Rig.ManagerA->SentStateFingerprints > 0);
    TestTrue(TEXT("B sent fingerprints"), Rig.ManagerB->SentStateFingerprints > 0);
    TestTrue(TEXT("A compared fingerprints with B's"), Rig.ManagerA->ComparedStateFingerprints > 0);
    TestTrue(TEXT("B compared fingerprints with A's"), Rig.ManagerB->ComparedStateFingerprints > 0);
    TestEqual(TEXT("Identical simulations never report a desync (A)"), Rig.ManagerA->DesyncCount, 0);
    TestEqual(TEXT("Identical simulations never report a desync (B)"), Rig.ManagerB->DesyncCount, 0);
    TestEqual(TEXT("No desync event (A)"), Rig.ListenerA->EventCount, 0);
    TestEqual(TEXT("No desync event (B)"), Rig.ListenerB->EventCount, 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackFingerprintMismatchTest, "RollbackCore.Desync.FingerprintMismatch", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackFingerprintMismatchTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FFingerprintRig Rig;
    Rig.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldA);
    };

    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupFingerprintRig(*this, Rig, 5)))
    {
        return false;
    }

    constexpr int32 PerturbFrame = 12;
    RollbackCore::Tests::RunFingerprintFrames(Rig, 0, 40, [&Rig](int32 Frame)
    {
        if (Frame == PerturbFrame)
        {
            // Outside the simulation: one machine's state drifts (a float difference,
            // a lost input nobody noticed). Nothing else in the code path notices.
            Rig.EntityA->Value += 1000;
        }
    });

    TestTrue(TEXT("The divergence was detected on at least one side"), Rig.ManagerA->DesyncCount + Rig.ManagerB->DesyncCount > 0);
    TestTrue(TEXT("Frames before the perturbation were compared and matched"), Rig.ManagerA->ComparedStateFingerprints > 0);

    const URollbackTestDesyncListener* Listeners[2] = { Rig.ListenerA, Rig.ListenerB };
    for (const URollbackTestDesyncListener* Listener : Listeners)
    {
        if (Listener->EventCount > 0)
        {
            TestEqual(TEXT("The event names the fingerprint check"), Listener->LastEntityName, FString(TEXT("StateFingerprint")));
            TestTrue(TEXT("The event is for a frame at or after the perturbation"), Listener->LastFrame >= PerturbFrame);
        }
    }
    return true;
}

// FORK: the mutation check, kept in the suite. Same perturbation as FingerprintMismatch,
// but with the comparison switched off: nothing may be reported. If this ever reports a
// desync, FingerprintMismatch is passing for the wrong reason.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackFingerprintNeedsComparisonTest, "RollbackCore.Desync.FingerprintNeedsComparison", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackFingerprintNeedsComparisonTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FFingerprintRig Rig;
    Rig.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldA);
    };

    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupFingerprintRig(*this, Rig, 5)))
    {
        return false;
    }

    Rig.ManagerA->bSkipStateFingerprintComparison = true;
    Rig.ManagerB->bSkipStateFingerprintComparison = true;

    RollbackCore::Tests::RunFingerprintFrames(Rig, 0, 40, [&Rig](int32 Frame)
    {
        if (Frame == 12)
        {
            Rig.EntityA->Value += 1000;
        }
    });

    TestTrue(TEXT("Fingerprints were still sent"), Rig.ManagerA->SentStateFingerprints > 0 && Rig.ManagerB->SentStateFingerprints > 0);
    TestEqual(TEXT("Without the comparison nothing is compared"), Rig.ManagerA->ComparedStateFingerprints + Rig.ManagerB->ComparedStateFingerprints, 0);
    TestEqual(TEXT("and the divergence goes unnoticed"), Rig.ManagerA->DesyncCount + Rig.ManagerB->DesyncCount, 0);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackFingerprintHeldBackTest, "RollbackCore.Desync.FingerprintWaitsForConfirmedInput", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackFingerprintHeldBackTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FFingerprintRig Rig;
    Rig.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.WorldA);
    };

    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupFingerprintRig(*this, Rig, 5)))
    {
        return false;
    }

    Rig.ManagerA->MaxRollbackDepthOverride = 8;
    Rig.EntityA->bInputConfirmed = false;

    // Frame 5 is a candidate once CurrentFrame passes it, but its input is a guess:
    // held back, not sent, and not yet given up on (10 - 5 is within the depth of 8).
    RollbackCore::Tests::RunFingerprintFrames(Rig, 0, 10);
    TestEqual(TEXT("Nothing is fingerprinted while the input is unconfirmed"), Rig.ManagerA->SentStateFingerprints, 0);
    // Candidate 0 is already past the depth by now (10 - 0 > 8) and is skipped; candidate 5
    // is still within it (10 - 5 <= 8): held back, not skipped.
    TestEqual(TEXT("Only the frame-0 candidate is skipped; frame 5 is held back while a correction is still possible"), Rig.ManagerA->SkippedStateFingerprints, 1);

    // Past the rollback depth the frame can no longer be corrected: skipped, still not sent.
    RollbackCore::Tests::RunFingerprintFrames(Rig, 10, 40);
    TestEqual(TEXT("Still nothing sent"), Rig.ManagerA->SentStateFingerprints, 0);
    TestTrue(TEXT("The unreachable frames are counted as skipped"), Rig.ManagerA->SkippedStateFingerprints > 1);
    TestEqual(TEXT("Nothing was compared (A has no local fingerprint)"), Rig.ManagerA->ComparedStateFingerprints, 0);
    TestEqual(TEXT("Nothing was compared (B never saw one from A)"), Rig.ManagerB->ComparedStateFingerprints, 0);
    TestEqual(TEXT("A skipped fingerprint is not a desync"), Rig.ManagerA->DesyncCount + Rig.ManagerB->DesyncCount, 0);

    // Once the input is final again, the next candidate goes out and is compared.
    Rig.EntityA->bInputConfirmed = true;
    RollbackCore::Tests::RunFingerprintFrames(Rig, 40, 60);
    TestTrue(TEXT("Fingerprinting resumes"), Rig.ManagerA->SentStateFingerprints > 0);
    TestTrue(TEXT("and is compared"), Rig.ManagerA->ComparedStateFingerprints > 0);
    TestEqual(TEXT("without a false desync"), Rig.ManagerA->DesyncCount + Rig.ManagerB->DesyncCount, 0);
    return true;
}

// FORK: match-start handshake. Same two-world loopback rig as the fingerprint tests.
// The core tickers do not run inside a test body, so the tests drive the handshake by
// hand: FlushTransport on both subsystems (sockets, reliable resends, timeout) plus
// PollMatchHandshake on both managers, with short sleeps in between.
namespace RollbackCore::Tests
{
    struct FMatchRig
    {
        FFingerprintRig Base;
        URollbackTestMatchListener* MatchListenerA = nullptr;
        URollbackTestMatchListener* MatchListenerB = nullptr;
    };

    bool SetupMatchRig(FAutomationTestBase& Test, FMatchRig& Rig)
    {
        // Interval 0: no fingerprints. The two entities start from different frames in
        // some tests, so a comparison would be a (correct) desync that is not the point here.
        if (!SetupFingerprintRig(Test, Rig.Base, 0))
        {
            return false;
        }

        Rig.MatchListenerA = NewObject<URollbackTestMatchListener>(GetTransientPackage());
        Rig.MatchListenerB = NewObject<URollbackTestMatchListener>(GetTransientPackage());
        Rig.Base.ManagerA->OnMatchStarted.AddDynamic(Rig.MatchListenerA, &URollbackTestMatchListener::OnStarted);
        Rig.Base.ManagerA->OnMatchStartFailed.AddDynamic(Rig.MatchListenerA, &URollbackTestMatchListener::OnFailed);
        Rig.Base.ManagerB->OnMatchStarted.AddDynamic(Rig.MatchListenerB, &URollbackTestMatchListener::OnStarted);
        Rig.Base.ManagerB->OnMatchStartFailed.AddDynamic(Rig.MatchListenerB, &URollbackTestMatchListener::OnFailed);
        return true;
    }

    /** Pumps both machines until neither manager is WaitingForPeer any more, or MaxSeconds pass. */
    bool PumpMatchHandshake(FFingerprintRig& Rig, double MaxSeconds)
    {
        const double EndSeconds = FPlatformTime::Seconds() + MaxSeconds;
        while (FPlatformTime::Seconds() < EndSeconds)
        {
            Rig.NetA->FlushTransport();
            Rig.NetB->FlushTransport();
            Rig.ManagerA->PollMatchHandshake();
            Rig.ManagerB->PollMatchHandshake();
            if (Rig.ManagerA->GetMatchState() != ERollbackMatchState::WaitingForPeer
                && Rig.ManagerB->GetMatchState() != ERollbackMatchState::WaitingForPeer)
            {
                return true;
            }
            FPlatformProcess::Sleep(0.002f);
        }
        return false;
    }
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchHandshakeAgreesTest, "RollbackCore.Match.HandshakeAgrees", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchHandshakeAgreesTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FMatchRig Rig;
    Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
    };
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
    {
        return false;
    }
    URollbackManager* A = Rig.Base.ManagerA;
    URollbackManager* B = Rig.Base.ManagerB;

    // A has already played 5 frames on its own, B none: the agreed start is the higher one.
    for (int32 Frame = 0; Frame < 5; ++Frame)
    {
        A->AdvanceFrame();
    }
    TestEqual(TEXT("A is at frame 5"), A->CurrentFrame, 5);
    TestEqual(TEXT("B is at frame 0"), B->CurrentFrame, 0);
    TestTrue(TEXT("Default state is Running (offline behaviour)"), A->GetMatchState() == ERollbackMatchState::Running);
    TestFalse(TEXT("Not a network match yet"), A->IsNetworkMatch());

    TestTrue(TEXT("A begins"), A->BeginNetworkMatch(0, 111));
    TestTrue(TEXT("B begins"), B->BeginNetworkMatch(0, 222));
    TestTrue(TEXT("A waits"), A->GetMatchState() == ERollbackMatchState::WaitingForPeer);
    TestTrue(TEXT("B waits"), B->GetMatchState() == ERollbackMatchState::WaitingForPeer);

    // Nothing moves while waiting, neither by AdvanceFrame nor by the time-based Tick.
    for (int32 Index = 0; Index < 3; ++Index)
    {
        A->AdvanceFrame();
        B->AdvanceFrame();
        A->Tick(1.0f);
        B->Tick(1.0f);
    }
    TestEqual(TEXT("A frozen while waiting"), A->CurrentFrame, 5);
    TestEqual(TEXT("B frozen while waiting"), B->CurrentFrame, 0);

    TestTrue(TEXT("Handshake settles"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 5.0));
    TestTrue(TEXT("A runs"), A->GetMatchState() == ERollbackMatchState::Running);
    TestTrue(TEXT("B runs"), B->GetMatchState() == ERollbackMatchState::Running);
    TestTrue(TEXT("A is a network match"), A->IsNetworkMatch());
    TestTrue(TEXT("B is a network match"), B->IsNetworkMatch());
    TestEqual(TEXT("A starts at the higher frame"), A->CurrentFrame, 5);
    TestEqual(TEXT("B jumps to the same frame"), B->CurrentFrame, 5);
    TestEqual(TEXT("A match start frame"), A->GetMatchStartFrame(), 5);
    TestEqual(TEXT("B match start frame"), B->GetMatchStartFrame(), 5);
    TestEqual(TEXT("Both sides agree on the seed"), A->GetMatchSeed(), B->GetMatchSeed());
    TestEqual(TEXT("The seed folds both proposals"), static_cast<uint32>(A->GetMatchSeed()), HashCombineFast(111u, 222u));
    TestTrue(TEXT("and is neither proposal alone"), A->GetMatchSeed() != 111 && A->GetMatchSeed() != 222);
    TestEqual(TEXT("A got OnMatchStarted once"), Rig.MatchListenerA->StartedCount, 1);
    TestEqual(TEXT("B got OnMatchStarted once"), Rig.MatchListenerB->StartedCount, 1);
    TestEqual(TEXT("Event carries the start frame"), Rig.MatchListenerB->StartedFrame, 5);
    TestEqual(TEXT("Event carries the seed"), Rig.MatchListenerB->StartedSeed, A->GetMatchSeed());
    TestEqual(TEXT("No failure event on A"), Rig.MatchListenerA->FailedCount, 0);
    TestEqual(TEXT("No failure event on B"), Rig.MatchListenerB->FailedCount, 0);

    A->AdvanceFrame();
    B->AdvanceFrame();
    TestEqual(TEXT("A simulates again"), A->CurrentFrame, 6);
    TestEqual(TEXT("B simulates again"), B->CurrentFrame, 6);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchConfigMismatchRefusedTest, "RollbackCore.Match.ConfigMismatchRefused", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchConfigMismatchRefusedTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FMatchRig Rig;
    Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
    };
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
    {
        return false;
    }
    URollbackManager* A = Rig.Base.ManagerA;
    URollbackManager* B = Rig.Base.ManagerB;

    // FORK: a failed handshake logs an Error (the clear reason the player/dev must see), which the automation framework would turn into a test failure. Expected here, once per failing manager.
    AddExpectedError(TEXT("Match start failed"), EAutomationExpectedErrorFlags::Contains, 2);
    A->InputDelayFrames = 2;
    B->InputDelayFrames = 3;
    A->AdvanceFrame();
    TestTrue(TEXT("A begins"), A->BeginNetworkMatch(0, 1));
    TestTrue(TEXT("B begins"), B->BeginNetworkMatch(0, 2));
    TestTrue(TEXT("Handshake settles"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 5.0));

    TestTrue(TEXT("A failed"), A->GetMatchState() == ERollbackMatchState::Failed);
    TestTrue(TEXT("B failed"), B->GetMatchState() == ERollbackMatchState::Failed);
    TestTrue(TEXT("A reason names the field"), A->LastMatchFailReason.Contains(TEXT("InputDelayFrames")));
    TestTrue(TEXT("B reason names the field"), B->LastMatchFailReason.Contains(TEXT("InputDelayFrames")));
    TestTrue(TEXT("A reason shows both values"), A->LastMatchFailReason.Contains(TEXT("local 2, remote 3")));
    TestTrue(TEXT("B reason shows both values"), B->LastMatchFailReason.Contains(TEXT("local 3, remote 2")));
    TestEqual(TEXT("A got OnMatchStartFailed once"), Rig.MatchListenerA->FailedCount, 1);
    TestEqual(TEXT("B got OnMatchStartFailed once"), Rig.MatchListenerB->FailedCount, 1);
    TestEqual(TEXT("No start event on A"), Rig.MatchListenerA->StartedCount, 0);
    TestEqual(TEXT("No start event on B"), Rig.MatchListenerB->StartedCount, 0);
    TestFalse(TEXT("A is not a network match"), A->IsNetworkMatch());
    TestFalse(TEXT("B is not a network match"), B->IsNetworkMatch());

    // A failed match stays frozen: no frame is consumed, by hand or by time.
    const int32 FrameA = A->CurrentFrame;
    const int32 FrameB = B->CurrentFrame;
    for (int32 Index = 0; Index < 3; ++Index)
    {
        A->AdvanceFrame();
        B->AdvanceFrame();
        A->Tick(1.0f);
        B->Tick(1.0f);
    }
    TestEqual(TEXT("A frozen after failing"), A->CurrentFrame, FrameA);
    TestEqual(TEXT("B frozen after failing"), B->CurrentFrame, FrameB);
    TestEqual(TEXT("The failure is reported once, not on every poll"), Rig.MatchListenerA->FailedCount, 1);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchEntitySetMismatchRefusedTest, "RollbackCore.Match.EntitySetMismatchRefused", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchEntitySetMismatchRefusedTest::RunTest(const FString& Parameters)
{
    // The description helper first: it must name EVERY differing compared field, and
    // must not compare StartFrame / SeedProposal (they are combined, not compared).
    {
        FRollbackMatchConfig Local;
        FRollbackMatchConfig Remote;
        TestTrue(TEXT("Identical configs are compatible"), FRollbackMatchConfig::DescribeMismatch(Local, Remote).IsEmpty());
        Remote.StartFrame = 99;
        Remote.SeedProposal = 12345;
        TestTrue(TEXT("Start frame and seed proposal are not compared"), FRollbackMatchConfig::DescribeMismatch(Local, Remote).IsEmpty());
        Remote.EntityCount = 3;
        Remote.EntityIdsHash = 7;
        Remote.GameConfigHash = 9;
        const FString Description = FRollbackMatchConfig::DescribeMismatch(Local, Remote);
        TestTrue(TEXT("Names the entity count"), Description.Contains(TEXT("EntityCount differs (local 0, remote 3)")));
        TestTrue(TEXT("Names the entity ids hash"), Description.Contains(TEXT("EntityIdsHash")));
        TestTrue(TEXT("Names the game config hash"), Description.Contains(TEXT("GameConfigHash")));
    }

    // Different entity COUNT on the two machines.
    {
        RollbackCore::Tests::FMatchRig Rig;
        Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
        Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
        ON_SCOPE_EXIT
        {
            RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
            RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
        };
        if (!TestTrue(TEXT("Rig built (count case)"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
        {
            return false;
        }

        AddExpectedError(TEXT("Match start failed"), EAutomationExpectedErrorFlags::Contains, 2);
        URollbackTestEntity* Extra = NewObject<URollbackTestEntity>(GetTransientPackage());
        Extra->EntityId = 5;
        Rig.Base.ManagerA->RegisterEntity(Extra);

        TestTrue(TEXT("A begins"), Rig.Base.ManagerA->BeginNetworkMatch());
        TestTrue(TEXT("B begins"), Rig.Base.ManagerB->BeginNetworkMatch());
        TestTrue(TEXT("Handshake settles"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 5.0));
        TestTrue(TEXT("A failed"), Rig.Base.ManagerA->GetMatchState() == ERollbackMatchState::Failed);
        TestTrue(TEXT("B failed"), Rig.Base.ManagerB->GetMatchState() == ERollbackMatchState::Failed);
        TestTrue(TEXT("A reason names the count"), Rig.Base.ManagerA->LastMatchFailReason.Contains(TEXT("EntityCount")));
        TestTrue(TEXT("B reason names the count"), Rig.Base.ManagerB->LastMatchFailReason.Contains(TEXT("EntityCount")));
        TestEqual(TEXT("Both got the failure event"), Rig.MatchListenerA->FailedCount + Rig.MatchListenerB->FailedCount, 2);
    }

    // Same count, different entity ID: only the ids hash differs.
    {
        RollbackCore::Tests::FMatchRig Rig;
        Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
        Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
        ON_SCOPE_EXIT
        {
            RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
            RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
        };
        if (!TestTrue(TEXT("Rig built (ids case)"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
        {
            return false;
        }

        AddExpectedError(TEXT("Match start failed"), EAutomationExpectedErrorFlags::Contains, 2);
        Rig.Base.EntityA->EntityId = 7;
        Rig.Base.ManagerA->RefreshEntityOrder();

        TestTrue(TEXT("A begins"), Rig.Base.ManagerA->BeginNetworkMatch());
        TestTrue(TEXT("B begins"), Rig.Base.ManagerB->BeginNetworkMatch());
        TestTrue(TEXT("Handshake settles"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 5.0));
        TestTrue(TEXT("A failed"), Rig.Base.ManagerA->GetMatchState() == ERollbackMatchState::Failed);
        TestTrue(TEXT("B failed"), Rig.Base.ManagerB->GetMatchState() == ERollbackMatchState::Failed);
        TestTrue(TEXT("A reason names the ids hash"), Rig.Base.ManagerA->LastMatchFailReason.Contains(TEXT("EntityIdsHash")));
        TestFalse(TEXT("but not the count, which matches"), Rig.Base.ManagerA->LastMatchFailReason.Contains(TEXT("EntityCount")));
    }
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchHandshakeSurvivesLossTest, "RollbackCore.Match.HandshakeSurvivesLoss", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchHandshakeSurvivesLossTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FMatchRig Rig;
    Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
    };
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
    {
        return false;
    }

    // A's next packets vanish: its first proposal, its accept and the first resends.
    // The config packets are reliable, so the handshake still has to agree.
    Rig.Base.NetA->SimulateOutgoingBurstLoss(4);

    TestTrue(TEXT("A begins"), Rig.Base.ManagerA->BeginNetworkMatch(0, 31));
    TestTrue(TEXT("B begins"), Rig.Base.ManagerB->BeginNetworkMatch(0, 47));
    TestTrue(TEXT("Handshake settles despite the loss"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 8.0));

    TestTrue(TEXT("Packets really were dropped"), Rig.Base.NetA->GetTransportStats().PacketsDroppedBySimulation > 0);
    TestTrue(TEXT("A runs"), Rig.Base.ManagerA->GetMatchState() == ERollbackMatchState::Running);
    TestTrue(TEXT("B runs"), Rig.Base.ManagerB->GetMatchState() == ERollbackMatchState::Running);
    TestEqual(TEXT("Same seed on both"), Rig.Base.ManagerA->GetMatchSeed(), Rig.Base.ManagerB->GetMatchSeed());
    TestEqual(TEXT("Same start frame on both"), Rig.Base.ManagerA->GetMatchStartFrame(), Rig.Base.ManagerB->GetMatchStartFrame());
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchTimeoutTest, "RollbackCore.Match.Timeout", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchTimeoutTest::RunTest(const FString& Parameters)
{
    URollbackCoreSettings* Settings = GetMutableDefault<URollbackCoreSettings>();
    const float PreviousTimeout = Settings->MatchHandshakeTimeoutSeconds;
    Settings->MatchHandshakeTimeoutSeconds = 0.3f;
    ON_SCOPE_EXIT { Settings->MatchHandshakeTimeoutSeconds = PreviousTimeout; };

    RollbackCore::Tests::FMatchRig Rig;
    Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
    };
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
    {
        return false;
    }

    // Only A begins: B never answers. The failure is logged as an Error (expected here).
    AddExpectedError(TEXT("Match start failed"), EAutomationExpectedErrorFlags::Contains, 1);
    TestTrue(TEXT("A begins"), Rig.Base.ManagerA->BeginNetworkMatch());
    TestTrue(TEXT("A waits"), Rig.Base.ManagerA->GetMatchState() == ERollbackMatchState::WaitingForPeer);
    TestTrue(TEXT("Handshake gives up"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 3.0));

    TestTrue(TEXT("A failed"), Rig.Base.ManagerA->GetMatchState() == ERollbackMatchState::Failed);
    TestTrue(TEXT("with the timeout reason"), Rig.Base.ManagerA->LastMatchFailReason.Contains(TEXT("timed out")));
    TestEqual(TEXT("and the event"), Rig.MatchListenerA->FailedCount, 1);
    TestTrue(TEXT("the subsystem says the same"), Rig.Base.NetA->GetMatchHandshakeFailReason().Contains(TEXT("timed out")));
    TestTrue(TEXT("B was never asked to wait"), Rig.Base.ManagerB->GetMatchState() == ERollbackMatchState::Running);
    TestFalse(TEXT("A is not a network match"), Rig.Base.ManagerA->IsNetworkMatch());

    const int32 Frame = Rig.Base.ManagerA->CurrentFrame;
    Rig.Base.ManagerA->AdvanceFrame();
    TestEqual(TEXT("A stays frozen"), Rig.Base.ManagerA->CurrentFrame, Frame);
    return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchRollbackBeforeStartCancelledTest, "RollbackCore.Match.RollbackBeforeStartCancelled", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchRollbackBeforeStartCancelledTest::RunTest(const FString& Parameters)
{
    RollbackCore::Tests::FMatchRig Rig;
    Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
    Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
    ON_SCOPE_EXIT
    {
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
        RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
    };
    if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
    {
        return false;
    }
    URollbackManager* A = Rig.Base.ManagerA;
    URollbackManager* B = Rig.Base.ManagerB;

    // A played 5 frames alone, so it HAS snapshots of frames 0-4; the agreed start is 5.
    for (int32 Frame = 0; Frame < 5; ++Frame)
    {
        A->AdvanceFrame();
    }
    TestTrue(TEXT("A begins"), A->BeginNetworkMatch(0, 3));
    TestTrue(TEXT("B begins"), B->BeginNetworkMatch(0, 4));
    TestTrue(TEXT("Handshake settles"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 5.0));
    TestEqual(TEXT("Both start at frame 5"), A->CurrentFrame + B->CurrentFrame, 10);

    for (int32 Frame = 0; Frame < 5; ++Frame)
    {
        A->AdvanceFrame();
        B->AdvanceFrame();
    }
    TestEqual(TEXT("A is at frame 10"), A->CurrentFrame, 10);
    TestEqual(TEXT("B is at frame 10"), B->CurrentFrame, 10);

    // Before the start: refused even on A, which still holds a snapshot of frame 3 -
    // B has none, so replaying from it would desync the two.
    TestFalse(TEXT("A refuses a rollback before the match start"), A->RollbackToFrame(3));
    TestEqual(TEXT("A counted a cancelled rollback"), A->CancelledRollbackCount, 1);
    TestEqual(TEXT("with the BeforeMatchStart reason"), A->LastCancelReason, FString(TEXT("BeforeMatchStart")));
    TestEqual(TEXT("and the frame asked for"), A->LastCancelledRollbackFrame, 3);
    TestEqual(TEXT("It is a desync like any cancelled rollback"), A->DesyncCount, 1);
    TestEqual(TEXT("A stayed in the present"), A->CurrentFrame, 10);

    TestFalse(TEXT("B refuses it too"), B->RollbackToFrame(4));
    TestEqual(TEXT("B reason"), B->LastCancelReason, FString(TEXT("BeforeMatchStart")));

    // The start frame itself and anything after it still work.
    TestTrue(TEXT("Rolling back to the start frame is allowed"), B->RollbackToFrame(5));
    TestTrue(TEXT("and after it"), A->RollbackToFrame(7));
    TestEqual(TEXT("no new cancel on B"), B->CancelledRollbackCount, 1);
    TestEqual(TEXT("no new cancel on A"), A->CancelledRollbackCount, 1);
    return true;
}

// FORK: the stall ("brake"). Tick() must stop taking fixed steps once the oldest
// frame a correction could still reach is an unconfirmed guess; AdvanceFrame() never
// stalls and a manager outside a handshaked match never stalls either.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FRollbackMatchStallWaitsForConfirmedInputTest, "RollbackCore.Match.StallWaitsForConfirmedInput", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FRollbackMatchStallWaitsForConfirmedInputTest::RunTest(const FString& Parameters)
{
    const int32 Hz = GetDefault<URollbackCoreSettings>()->FixedTickRateHz;
    // Same expression as the manager's, so one Tick(Step) is exactly one fixed step.
    const float Step = Hz > 0 ? 1.0f / static_cast<float>(Hz) : 1.0f / 60.0f;
    constexpr int32 Depth = 5;

    {
        RollbackCore::Tests::FMatchRig Rig;
        Rig.Base.WorldA = RollbackCore::Tests::CreateTestWorld();
        Rig.Base.WorldB = RollbackCore::Tests::CreateTestWorld();
        ON_SCOPE_EXIT
        {
            RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldB);
            RollbackCore::Tests::DestroyTestWorld(Rig.Base.WorldA);
        };
        if (!TestTrue(TEXT("Rig built"), RollbackCore::Tests::SetupMatchRig(*this, Rig)))
        {
            return false;
        }
        URollbackManager* A = Rig.Base.ManagerA;
        URollbackManager* B = Rig.Base.ManagerB;

        // The depth is part of the compared match config, so both sides set it.
        A->MaxRollbackDepthOverride = Depth;
        B->MaxRollbackDepthOverride = Depth;
        TestTrue(TEXT("A begins"), A->BeginNetworkMatch(0, 5));
        TestTrue(TEXT("B begins"), B->BeginNetworkMatch(0, 6));
        TestTrue(TEXT("Handshake settles"), RollbackCore::Tests::PumpMatchHandshake(Rig.Base, 5.0));
        TestTrue(TEXT("A is a network match"), A->IsNetworkMatch());
        const int32 Start = A->GetMatchStartFrame();

        // A's input is a guess from the very first frame and never confirms.
        Rig.Base.EntityA->bInputConfirmed = false;
        for (int32 Index = 0; Index < 20; ++Index)
        {
            A->Tick(Step);
        }
        TestEqual(TEXT("A ran exactly Depth frames past the match start, then waited"), A->CurrentFrame, Start + Depth);
        TestTrue(TEXT("The refused steps were counted"), A->StalledSteps > 0);

        const int32 StalledBefore = A->StalledSteps;
        A->Tick(Step);
        TestEqual(TEXT("Still waiting"), A->CurrentFrame, Start + Depth);
        TestEqual(TEXT("and still counting"), A->StalledSteps, StalledBefore + 1);

        // A stalled Tick leaves no backlog: a long wait does not turn into a burst.
        A->Tick(5.0f);
        TestEqual(TEXT("A long stalled Tick still does not step"), A->CurrentFrame, Start + Depth);

        // The stall belongs to Tick only: a game or test that drives AdvanceFrame itself is never held.
        A->AdvanceFrame();
        TestEqual(TEXT("AdvanceFrame is never stalled"), A->CurrentFrame, Start + Depth + 1);

        // The input is final again: Tick resumes, one step per step of time (no catch-up burst).
        Rig.Base.EntityA->bInputConfirmed = true;
        A->Tick(Step);
        TestEqual(TEXT("Tick resumes once the input is confirmed"), A->CurrentFrame, Start + Depth + 2);

        // B's inputs are always confirmed: it free-runs.
        for (int32 Index = 0; Index < 20; ++Index)
        {
            B->Tick(Step);
        }
        TestEqual(TEXT("A manager with confirmed input never waits"), B->CurrentFrame, Start + 20);
        TestEqual(TEXT("and counts no stalls"), B->StalledSteps, 0);
    }

    // Offline (no handshake): unconfirmed input changes nothing, the manager free-runs as before.
    {
        UWorld* World = RollbackCore::Tests::CreateTestWorld();
        ON_SCOPE_EXIT { RollbackCore::Tests::DestroyTestWorld(World); };
        RollbackCore::Tests::FEntityRig Rig;
        if (!TestTrue(TEXT("Offline rig built"), RollbackCore::Tests::MakeEntityRig(World, Rig)))
        {
            return false;
        }
        Rig.Manager->MaxRollbackDepthOverride = Depth;
        Rig.A->bInputConfirmed = false;
        for (int32 Index = 0; Index < 20; ++Index)
        {
            Rig.Manager->Tick(Step);
        }
        TestEqual(TEXT("Offline play ignores unconfirmed input"), Rig.Manager->CurrentFrame, 20);
        TestEqual(TEXT("and never stalls"), Rig.Manager->StalledSteps, 0);
    }
    return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
