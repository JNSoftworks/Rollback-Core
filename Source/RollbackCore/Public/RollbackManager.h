// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Entity order, checksums, the fixed-step loop and debug drawing all differ from
// upstream; see the "FORK:" notes here and in RollbackManager.cpp.

#pragma once

#include "CoreMinimal.h"
#include "Subsystems/WorldSubsystem.h"
#include "RollbackEntity.h"
#include "RollbackStateComponent.h"
#include "Containers/Ticker.h"
#include "RollbackManager.generated.h"

USTRUCT(BlueprintType)
struct FRollbackDebugFrameRecord
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 Frame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    FString EntityName;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    bool bStateAvailable = false;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    FVector Location = FVector::ZeroVector;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    FRotator Rotation = FRotator::ZeroRotator;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    FVector Velocity = FVector::ZeroVector;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 SavedByteCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 SavedChecksum = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    FRollbackInput Input;
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FRollbackDesyncSignature, int32, Frame, const FString&, EntityName, int32, ChecksumMismatch);

UCLASS()
class ROLLBACKCORE_API URollbackManager : public UWorldSubsystem
{
	GENERATED_BODY()

public:
	virtual void Initialize(FSubsystemCollectionBase& Collection) override;
	virtual void Deinitialize() override;
    void Tick(float DeltaTime);

    UFUNCTION(BlueprintCallable, Category = "Rollback")
    void RegisterEntity(TScriptInterface<IRollbackEntity> Entity);
    
    UFUNCTION(BlueprintCallable, Category = "Rollback")
    void UnregisterEntity(TScriptInterface<IRollbackEntity> Entity);

    UFUNCTION(BlueprintCallable, Category = "Rollback")
    void AdvanceFrame();

    /**
     * Rewinds every entity to Frame and re-simulates up to the present.
     *
     * FORK: returns true only if the rollback ran. It is CANCELLED - nothing
     * replayed, every entity left in the present, a desync recorded - when
     *  - the rollback is deeper than GetEffectiveMaxRollbackDepth() ("RollbackTooDeep"), or
     *  - any entity cannot restore Frame (IRollbackEntity::LoadRollbackState false).
     * Replaying anyway would re-simulate the frames on top of the present state,
     * i.e. simulate them twice, and the two peers would silently diverge. A
     * request for a frame that is not in the past (Frame >= CurrentFrame or
     * negative) is ignored and returns false without recording anything.
     * CurrentFrame and bIsReplayingRollback are never changed by a cancel.
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback")
    bool RollbackToFrame(int32 Frame, int32 EarliestMismatchFrame = -1);

    /**
     * FORK: the deepest rollback RollbackToFrame will perform, in frames:
     * MaxRollbackDepthOverride if it is above 0, else URollbackCoreSettings::
     * MaxRollbackDepthFrames. 0 or less = no limit.
     */
    UFUNCTION(BlueprintPure, Category = "Rollback")
    int32 GetEffectiveMaxRollbackDepth() const;

    /**
     * FORK: re-sorts the simulation order. Call it if an entity's
     * GetRollbackEntityId() changes after it registered (e.g. player slots assigned
     * once the match starts).
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback")
    void RefreshEntityOrder();

    /**
     * FORK: true while past frames are being re-simulated. Anything with a
     * side effect outside the simulation - VFX, audio, UI, debug drawing, telemetry -
     * must check this and do nothing, or it fires again on every correction.
     */
    UFUNCTION(BlueprintPure, Category = "Rollback")
    bool IsReplayingRollback() const { return bIsReplayingRollback; }

    UFUNCTION(BlueprintCallable, Category = "Rollback|Debug")
    void DrawDebugState(int32 Frame);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Debug")
    TArray<FRollbackDebugFrameRecord> GetDebugFrameRecords(int32 Frame) const;

    UFUNCTION(BlueprintCallable, Category = "Rollback|Debug")
    TArray<int32> GetAvailableDebugFrames() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Debug")
    int32 GetOldestAvailableDebugFrame() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Debug")
    int32 GetNewestAvailableDebugFrame() const;

    UFUNCTION(BlueprintCallable, Category = "Rollback|Debug")
    bool SetDebugScrubFrame(int32 Frame);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Debug")
    bool StepDebugScrubFrame(int32 FrameDelta);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Debug")
    void SetDebugScrubFollowLive(bool bInFollowLive);

    UPROPERTY(BlueprintReadOnly, Category = "Rollback")
    int32 CurrentFrame;

    /**
     * FORK: defaults OFF. Debug drawing is per-entity work inside the simulation
     * loop, which a rollback runs once per replayed frame; it is not something a
     * competitive build should pay for unless it is asked for.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Debug")
    bool bEnableVisualDebugging = false;

    /**
     * FORK: hard cap on fixed steps consumed per engine tick - see Tick().
     * At 60Hz, 4 steps lets the sim absorb a ~66ms hitch before it gives up on the
     * backlog rather than trying to catch up all at once.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback", meta = (ClampMin = "1", ClampMax = "60"))
    int32 MaxSimulationStepsPerTick = 4;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Debug", meta = (ClampMin = "0"))
    int32 DebugLiveFrameLag = 5;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Debug")
    bool bDebugScrubFollowsLive = true;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 DebugScrubFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 RollbackCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRollbackFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRollbackEndFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRollbackFramesReplayed = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRollbackRestoredStates = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Debug")
    int32 LastRollbackSavedStates = 0;

    /**
     * FORK: per-manager override of URollbackCoreSettings::MaxRollbackDepthFrames.
     * 0 or less = use the settings. Tests and games that deliberately roll back
     * deeper than the project default (or want it tighter) set this instead of
     * touching the shared settings object.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback", meta = (ClampMin = "0"))
    int32 MaxRollbackDepthOverride = 0;

    /** FORK: rollbacks refused (too deep, or an entity could not restore). */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 CancelledRollbackCount = 0;

    /** FORK: why the last cancelled rollback was cancelled: "RollbackTooDeep" or the failing entity's name. Empty if none. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    FString LastCancelReason;

    /** FORK: the Frame the last cancelled rollback asked for, -1 if none. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 LastCancelledRollbackFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 DesyncCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 LastDesyncFrame = -1;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Desync")
    FRollbackDesyncSignature OnDesyncDetected;

    /**
     * FORK: every this-many frames, while a peer is connected, the manager hashes the
     * snapshot of that frame across ALL entities (IRollbackEntity::
     * GetRollbackStateFingerprint), sends the hash to the peers and compares it with
     * the one they sent for the same frame. A mismatch is a real desync - float
     * differences between CPUs, a lost input nobody noticed - and goes through the
     * normal desync path (DesyncCount, OnDesyncDetected with EntityName
     * "StateFingerprint", RecordDesync). 0 = off.
     *
     * Both peers must register the same set of entities and use the same interval.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Desync", meta = (ClampMin = "0"))
    int32 StateFingerprintIntervalFrames = 30;

    /**
     * FORK: test/debug switch. true = fingerprints are still computed and sent but
     * the received ones are never compared. Exists so a test can prove that the
     * detection really comes from the comparison (RollbackCore.Desync.
     * FingerprintNeedsComparison), i.e. the mutation check lives in the suite.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Debug")
    bool bSkipStateFingerprintComparison = false;

    /** FORK: fingerprints computed and sent. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 SentStateFingerprints = 0;

    /** FORK: local/remote pairs that were compared and matched. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 ComparedStateFingerprints = 0;

    /** FORK: candidate frames dropped without a fingerprint (unconfirmed input past the rollback depth, or an entity could not provide one). */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Desync")
    int32 SkippedStateFingerprints = 0;

private:
    void SimulateFrame(int32 Frame);

    /** FORK: shared bookkeeping of a refused rollback; see RollbackToFrame. */
    void CancelRollback(int32 Frame, const FString& Reason);

    /** FORK: puts RegisteredEntities into a peer-independent order. */
    void SortRegisteredEntities();

    /** FORK: end-of-AdvanceFrame work of the cross-peer state fingerprint check. */
    void UpdateStateFingerprints();

    /** Next frame (a multiple of the interval) not yet sent or skipped. */
    int32 NextFingerprintFrame = 0;

    /** Frame -> combined fingerprint, ours and the peer's. Pruned to ~8 intervals. */
    TMap<int32, uint32> LocalStateFingerprints;
    TMap<int32, uint32> RemoteStateFingerprints;

    /** Frames already compared, so a redundant duplicate is not compared again. */
    TSet<int32> ComparedFingerprintFrames;

    /** FORK: kept in GetRollbackEntityId() order, never in registration order. */
    UPROPERTY()
    TArray<TScriptInterface<IRollbackEntity>> RegisteredEntities;

    FTSTicker::FDelegateHandle TickHandle;
    bool TickFunction(float DeltaTime);

    // FORK: double. A float accumulator loses low bits against the fixed step and
    // drifts measurably over a match.
    double Accumulator = 0.0;
    float FixedTimeStep = 1.0f / 60.0f;
    bool bIsReplayingRollback = false;
};
