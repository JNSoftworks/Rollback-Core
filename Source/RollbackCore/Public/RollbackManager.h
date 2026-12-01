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
#include "RollbackNetTypes.h"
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

// FORK: match-start handshake events (see BeginNetworkMatch).
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FRollbackMatchStartedSignature, int32, StartFrame, int32, Seed);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FRollbackMatchStartFailedSignature, const FString&, Reason);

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

    /**
     * FORK: simulates one frame. Does nothing while the match state is not Running
     * (waiting for the handshake, or failed): frames must not be consumed before both
     * machines agreed on frame 0.
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback")
    void AdvanceFrame();

    /**
     * FORK: starts the match-start handshake with the connected peer(s). Builds this
     * machine's FRollbackMatchConfig from its own state (tick rate, effective rollback
     * depth, fingerprint interval, InputDelayFrames, registered entities, StartFrame =
     * CurrentFrame), freezes the simulation (WaitingForPeer) and hands the proposal to
     * URollbackNetSubsystem::BeginMatchHandshake. When both machines agree, CurrentFrame
     * and MatchStartFrame become the agreed start frame, MatchSeed the agreed seed, the
     * state goes to Running and OnMatchStarted fires; when they do not (a different
     * config, a timeout, a peer on another build) the state goes to Failed and
     * OnMatchStartFailed carries the reason. Register every entity BEFORE calling it:
     * the roster is part of what is compared.
     *
     * GameConfigHash: game-defined extra that must match (character, stage, rules).
     * SeedProposal: this machine's seed proposal, 0 = pick a random one.
     * Returns false (state unchanged, reason in LastMatchFailReason and the log) when
     * the handshake could not even start, e.g. no running transport or no peer.
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback|Match")
    bool BeginNetworkMatch(int32 GameConfigHash = 0, int32 SeedProposal = 0);

    /**
     * FORK: advances the handshake (timeout, agreement, failure) without waiting for a
     * tick. Tick() calls it every engine tick while the match is not Running; a test
     * that drives frames by hand calls it directly.
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback|Match")
    void PollMatchHandshake();

    UFUNCTION(BlueprintPure, Category = "Rollback|Match")
    ERollbackMatchState GetMatchState() const { return MatchState; }

    UFUNCTION(BlueprintPure, Category = "Rollback|Match")
    int32 GetMatchSeed() const { return MatchSeed; }

    UFUNCTION(BlueprintPure, Category = "Rollback|Match")
    int32 GetMatchStartFrame() const { return MatchStartFrame; }

    /** FORK: true once a handshake agreed; offline play never sets it. */
    UFUNCTION(BlueprintPure, Category = "Rollback|Match")
    bool IsNetworkMatch() const { return bNetworkMatch; }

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

    /**
     * FORK: frames the local input of a networked fighter is delayed before it is used,
     * from URollbackCoreSettings::DefaultInputDelayFrames at Initialize. Part of the
     * match configuration both machines compare at the handshake. Set it BEFORE
     * BeginNetworkMatch. Per-manager, like MaxRollbackDepthOverride.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match", meta = (ClampMin = "0", ClampMax = "10"))
    int32 InputDelayFrames = 2;

    /** FORK: the agreed match seed (valid after OnMatchStarted), 0 before. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Match")
    int32 MatchSeed = 0;

    /** FORK: first frame of the match; RollbackToFrame refuses anything before it (no snapshots exist there). */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Match")
    int32 MatchStartFrame = 0;

    /**
     * FORK: fixed steps Tick() refused because stepping would have made an unconfirmed
     * (guessed) input uncorrectable, i.e. deeper than the rollback depth. Only counts in
     * a handshaked network match; AdvanceFrame() never stalls.
     */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Match")
    int32 StalledSteps = 0;

    /** FORK: why the last handshake failed, empty if none did. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Match")
    FString LastMatchFailReason;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Match")
    FRollbackMatchStartedSignature OnMatchStarted;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Match")
    FRollbackMatchStartFailedSignature OnMatchStartFailed;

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
     * Deliberately NOT exposed to the editor or Blueprints: ticking it by accident
     * would ship a game that never notices a state desync. Only C++ (tests) sets it.
     */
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

    /** FORK: true when Tick() must not take the next fixed step; see the body for the off-by-one. */
    bool ShouldStallForInput() const;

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

    // FORK: Running by default = offline play and every game that never starts a
    // handshake behave exactly as before. Only BeginNetworkMatch leaves it.
    ERollbackMatchState MatchState = ERollbackMatchState::Running;
    bool bNetworkMatch = false;

    // FORK: double. A float accumulator loses low bits against the fixed step and
    // drifts measurably over a match.
    double Accumulator = 0.0;
    float FixedTimeStep = 1.0f / 60.0f;
    bool bIsReplayingRollback = false;
};
