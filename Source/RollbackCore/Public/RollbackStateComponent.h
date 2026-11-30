// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Input is quantized and the snapshot checksum covers the transform; see "FORK:".

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "Misc/Crc.h"
#include "RollbackEntity.h"
#include "UObject/Interface.h"
#include "RollbackStateComponent.generated.h"

/**
 * One frame of input for one entity.
 *
 * FORK: Axes are only meaningful on a fixed 1/1024 grid, and equality is defined on
 * the resulting integers rather than on the FVector.
 *
 * Why: FVector is double in UE5, but the wire format narrowed each axis to float and
 * widened it back on the far side. The receiver therefore simulated a value the
 * sender never held, while operator== did an exact double compare - so an input
 * compared unequal to its own round trip, every remote frame looked like a
 * correction, and the two peers really were simulating different numbers.
 *
 * Quantizing fixes both halves: the wire carries the integer, and the comparison
 * cannot see anything the wire cannot carry. 1024 is a power of two, so a quantized
 * value is exactly representable in float and double alike.
 *
 * Anything entering the simulation or the transport is quantized for you
 * (URollbackStateComponent input buffer, URollbackNetSubsystem send/receive). Call
 * Quantize() yourself only if you need to compare a raw value against a stored one.
 */
USTRUCT(BlueprintType)
struct FRollbackInput
{
    GENERATED_BODY()

    /** Quantization steps per axis unit. Power of two: exact in float and double. */
    static constexpr int32 AxisQuantizationSteps = 1024;

    /** Clamp for the quantized axis; matches the int16 field used on the wire. */
    static constexpr int32 MaxQuantizedAxis = 32767;

    UPROPERTY(BlueprintReadWrite, Category = "Rollback")
    int32 Buttons = 0;

    /** Continuous axes. Canonical values sit on the quantization grid. */
    UPROPERTY(BlueprintReadWrite, Category = "Rollback")
    FVector Axes = FVector::ZeroVector;

    static int32 QuantizeAxis(double Value)
    {
        // A non-finite axis would otherwise poison every later frame; treat it as neutral.
        if (!FMath::IsFinite(Value))
        {
            return 0;
        }

        const double Scaled = FMath::FloorToDouble(Value * static_cast<double>(AxisQuantizationSteps) + 0.5);
        const double Clamped = FMath::Clamp(Scaled, -static_cast<double>(MaxQuantizedAxis), static_cast<double>(MaxQuantizedAxis));
        return static_cast<int32>(Clamped);
    }

    static double DequantizeAxis(int32 Quantized)
    {
        return static_cast<double>(Quantized) / static_cast<double>(AxisQuantizationSteps);
    }

    /** Snaps Axes onto the grid so the stored value is exactly what the wire carries. */
    void Quantize()
    {
        Axes.X = DequantizeAxis(QuantizeAxis(Axes.X));
        Axes.Y = DequantizeAxis(QuantizeAxis(Axes.Y));
        Axes.Z = DequantizeAxis(QuantizeAxis(Axes.Z));
    }

    FIntVector GetQuantizedAxes() const
    {
        return FIntVector(QuantizeAxis(Axes.X), QuantizeAxis(Axes.Y), QuantizeAxis(Axes.Z));
    }

    void SetQuantizedAxes(const FIntVector& InQuantizedAxes)
    {
        Axes = FVector(DequantizeAxis(InQuantizedAxes.X), DequantizeAxis(InQuantizedAxes.Y), DequantizeAxis(InQuantizedAxes.Z));
    }

    bool operator==(const FRollbackInput& Other) const
    {
        // FORK: quantized compare. See the struct comment - an exact FVector compare
        // reported a mismatch between a local input and the same input after its
        // float round trip on the wire, which showed up as constant spurious rollbacks.
        return Buttons == Other.Buttons && GetQuantizedAxes() == Other.GetQuantizedAxes();
    }

    bool operator!=(const FRollbackInput& Other) const
    {
        return !(*this == Other);
    }
};

UINTERFACE(MinimalAPI)
class URollbackInputProvider : public UInterface
{
    GENERATED_BODY()
};

class ROLLBACKCORE_API IRollbackInputProvider
{
    GENERATED_BODY()

public:
    virtual bool GetRollbackInput(FRollbackInput& OutInput) { return false; }
};

USTRUCT(BlueprintType)
struct FRollbackFrameState
{
    GENERATED_BODY()

    UPROPERTY()
    TArray<uint8> ActorData;

    UPROPERTY()
    FVector Location;

    UPROPERTY()
    FQuat Rotation;

    UPROPERTY()
    FVector Velocity;

    FRollbackFrameState() : Location(FVector::ZeroVector), Rotation(FQuat::Identity), Velocity(FVector::ZeroVector) {}

    /**
     * FORK: the checksum covers the transform as well as the reflected SaveGame bytes.
     * It used to hash ActorData only, so a divergence in position, rotation or
     * velocity - the single thing a rollback desync check exists to catch - produced
     * an identical checksum on both peers and was reported as agreement.
     */
    uint32 ComputeChecksum() const
    {
        // Copied into a packed array so struct padding cannot leak into the hash.
        const double TransformValues[10] = {
            Location.X, Location.Y, Location.Z,
            Rotation.X, Rotation.Y, Rotation.Z, Rotation.W,
            Velocity.X, Velocity.Y, Velocity.Z
        };

        uint32 Checksum = FCrc::MemCrc32(TransformValues, sizeof(TransformValues));
        if (ActorData.Num() > 0)
        {
            Checksum = FCrc::MemCrc32(ActorData.GetData(), ActorData.Num(), Checksum);
        }
        return Checksum;
    }
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FOnRollbackTickSignature, float, DeltaTime, int32, Frame, FRollbackInput, Input);

UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent))
class ROLLBACKCORE_API URollbackStateComponent : public UActorComponent, public IRollbackEntity
{
	GENERATED_BODY()

public:	
	URollbackStateComponent();

    virtual void BeginPlay() override;
    virtual void RollbackTick(float DeltaTime, int32 Frame, bool bIsReplay) override;
    virtual void SaveRollbackState(int32 Frame) override;
    virtual bool LoadRollbackState(int32 Frame) override;
    virtual int32 GetRollbackEntityId() const override { return RollbackEntityId; }
    /** FORK: FRollbackFrameState::ComputeChecksum() of StateBuffer[Frame]; false if that frame is not buffered. */
    virtual bool GetRollbackStateFingerprint(int32 Frame, uint32& OutFingerprint) const override;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback")
    int32 MaxBufferSize = 60;

    /**
     * FORK: stable simulation order key - see IRollbackEntity::GetRollbackEntityId.
     * Set it from the match slot (player 0, player 1, ...), the same value on every
     * peer. Left at INDEX_NONE the manager falls back to object names and warns.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback")
    int32 RollbackEntityId = INDEX_NONE;

    /**
     * Buffer for states.
     * FORK: keyed by the frame each state is the START of - the state that frame's
     * input is applied to. See IRollbackEntity::SaveRollbackState.
     */
    UPROPERTY()
    TMap<int32, FRollbackFrameState> StateBuffer;

    // Buffer for inputs
    UPROPERTY()
    TMap<int32, FRollbackInput> InputBuffer;

    /**
     * The input to be used for the current local frame before tick.
     * FORK: quantized in place when a new frame consumes it, so what you read back
     * here is what the simulation and the wire actually used.
     */
    UPROPERTY(BlueprintReadWrite, Category = "Rollback|Input")
    FRollbackInput CurrentLocalInput;

    UFUNCTION(BlueprintCallable, Category = "Rollback|Input")
    void InjectInputForFrame(int32 Frame, FRollbackInput Input);

    UFUNCTION(BlueprintPure, Category = "Rollback|Input")
    FRollbackInput GetInputForFrame(int32 Frame) const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Debug")
    int32 GetTrackedPropertyCount() const { return TrackedProperties.Num(); }

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastSavedFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRestoredFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastSavedByteCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRestoredByteCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastSavedChecksum = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRestoredChecksum = 0;

    // Event fired during a deterministic tick, where BP applies inputs
    UFUNCTION(BlueprintImplementableEvent, Category = "Rollback")
    void OnRollbackTick(float DeltaTime, int32 Frame, FRollbackInput Input);

    UPROPERTY(BlueprintAssignable, Category = "Rollback")
    FOnRollbackTickSignature OnRollbackTickDelegate;

private:
    void SaveActorVariables(TArray<uint8>& OutData);
    void LoadActorVariables(const TArray<uint8>& InData);

    /** Quantizes, stores and window-trims one frame of input. Single entry point for the buffer. */
    void BufferInputForFrame(int32 Frame, FRollbackInput Input);

    /** Nearest recorded input strictly BEFORE the given frame; never looks forward. */
    bool FindLastKnownInput(int32 BeforeFrame, FRollbackInput& OutInput) const;

    /** Restores physics/movement velocity from a snapshot. */
    void RestoreVelocity(const FRollbackFrameState& State);

    TArray<FProperty*> TrackedProperties;

    /** Highest frame ever written to InputBuffer; anchors window eviction. */
    int32 NewestBufferedInputFrame = INDEX_NONE;
};
