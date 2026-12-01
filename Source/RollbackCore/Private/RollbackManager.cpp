// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Deterministic entity ordering, transform-aware checksums, a clamped fixed-step
// loop and replay-safe debug drawing; see the "FORK:" notes below.

#include "RollbackManager.h"
#include "Algo/Sort.h"
#include "DrawDebugHelpers.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "Misc/Crc.h"
#include "RollbackCore.h"
#include "RollbackCoreSettings.h"
#include "RollbackDemoEnvironment.h"
#include "RollbackNetSubsystem.h"

void URollbackManager::Initialize(FSubsystemCollectionBase& Collection)
{
    Super::Initialize(Collection);
    CurrentFrame = 0;

    if (const URollbackCoreSettings* Settings = GetDefault<URollbackCoreSettings>())
    {
        FixedTimeStep = Settings->FixedTickRateHz > 0
            ? 1.0f / static_cast<float>(Settings->FixedTickRateHz)
            : 1.0f / 60.0f;
        bEnableVisualDebugging = Settings->bEnableVisualDebuggingByDefault;
        DebugLiveFrameLag = Settings->DebugLiveFrameLag;
        InputDelayFrames = Settings->DefaultInputDelayFrames;
    }

    TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &URollbackManager::TickFunction));
}

void URollbackManager::Deinitialize()
{
    FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
    Super::Deinitialize();
}

bool URollbackManager::TickFunction(float DeltaTime)
{
    Tick(DeltaTime);
    return true;
}

void URollbackManager::Tick(float DeltaTime)
{
    // FORK: until both machines agreed on frame 0 (or after they failed to) the
    // simulation neither steps nor builds a time backlog - otherwise the first tick
    // after the handshake would burst through the seconds spent waiting.
    if (MatchState != ERollbackMatchState::Running)
    {
        PollMatchHandshake();
        if (MatchState != ERollbackMatchState::Running)
        {
            return;
        }
        Accumulator = 0.0;
    }

    Accumulator += static_cast<double>(DeltaTime);

    // FORK: the number of fixed steps per engine tick is clamped. The old unbounded
    // while() turned a single hitch (level stream, alt-tab, a breakpoint) into a
    // burst of dozens of simulated frames, which costs more time than the hitch did
    // and so feeds the next hitch - the classic spiral of death, and in a rollback
    // build every one of those frames can also drag a resim behind it.
    const int32 MaxSteps = FMath::Max(1, MaxSimulationStepsPerTick);
    int32 StepsThisTick = 0;
    const double FixedStep = static_cast<double>(FixedTimeStep);

    while (Accumulator >= FixedStep && StepsThisTick < MaxSteps)
    {
        // FORK: the brake. See ShouldStallForInput for the reasoning; it never applies
        // to AdvanceFrame() itself (tests and games that own the loop drive that
        // directly), only to this wall-clock driven loop.
        if (ShouldStallForInput())
        {
            // Count the fixed steps we refuse and keep only the sub-step remainder:
            // a backlog here would make the machine burst-run the moment the input
            // arrives, and then stall again on the very next frame.
            StalledSteps += FMath::Max(1, static_cast<int32>(Accumulator / FixedStep));
            Accumulator = FMath::Fmod(Accumulator, FixedStep);
            return;
        }

        AdvanceFrame();
        Accumulator -= FixedStep;
        ++StepsThisTick;
    }

    if (Accumulator >= FixedStep)
    {
        // FORK: the backlog we refused to simulate is DROPPED, keeping only the
        // sub-step remainder so the phase within the step is preserved. Carrying it
        // forward guarantees the spiral; dropping it means a hitched peer's frame
        // counter falls behind the other peer's. That is the right trade because a
        // local wall clock cannot keep two machines on the same frame number anyway -
        // frame alignment has to come from the transport (frame-advantage stalls) or
        // from the game driving AdvanceFrame() itself.
        Accumulator = FMath::Fmod(Accumulator, FixedStep);
    }
}

bool URollbackManager::ShouldStallForInput() const
{
    // Only a handshaked match: offline play and tests that never negotiated a match
    // keep free-running exactly as before, whatever their entities report.
    if (!bNetworkMatch || MatchState != ERollbackMatchState::Running)
    {
        return false;
    }

    // No depth limit means a correction can always be replayed, so there is nothing
    // to protect by waiting.
    const int32 Depth = GetEffectiveMaxRollbackDepth();
    if (Depth <= 0)
    {
        return false;
    }

    // Off by one, worked out: RollbackToFrame(X) is allowed while CurrentFrame - X <=
    // Depth. If we step now CurrentFrame becomes C + 1, so a frame X <= C - Depth that
    // is still a guess could never be corrected any more (C + 1 - X > Depth): the
    // rollback would be cancelled and the two machines would silently diverge. Not
    // stepping keeps C - X <= Depth, i.e. the correction is still possible when the
    // input finally arrives. Confirmation is cumulative (every older frame is
    // confirmed too), so asking about the single oldest frame is enough.
    //
    // With InputDelayFrames = 2 and a depth of 12, a correction can still cover about
    // 14 frames (~230 ms round trip at 60 fps). Beyond that, the machine that runs
    // ahead waits for the other instead of cancelling a too-deep rollback. They cannot
    // wait for each other forever: both stalling would need each to be more than Depth
    // frames ahead of the other.
    const int32 OldestRisky = CurrentFrame - Depth;
    if (OldestRisky < MatchStartFrame)
    {
        return false;
    }

    for (const TScriptInterface<IRollbackEntity>& Entity : RegisteredEntities)
    {
        if (Entity && !Entity->IsRollbackInputConfirmed(OldestRisky))
        {
            return true;
        }
    }
    return false;
}

void URollbackManager::RegisterEntity(TScriptInterface<IRollbackEntity> Entity)
{
    if (!RegisteredEntities.Contains(Entity))
    {
        // FORK: the ordering contract is checked once, here, rather than on every
        // re-sort - a mis-set id is a setup mistake and should be reported once.
        if (const IRollbackEntity* NewEntity = Entity.GetInterface())
        {
            const int32 NewEntityId = NewEntity->GetRollbackEntityId();
            if (NewEntityId == INDEX_NONE)
            {
                UE_LOG(LogRollbackCore, Warning,
                    TEXT("Rollback entity '%s' registered without a RollbackEntityId. Simulation order falls back to object name, which is not guaranteed to match other peers."),
                    *GetNameSafe(Entity.GetObject()));
            }
            else
            {
                for (const TScriptInterface<IRollbackEntity>& Existing : RegisteredEntities)
                {
                    const IRollbackEntity* ExistingEntity = Existing.GetInterface();
                    if (ExistingEntity && ExistingEntity->GetRollbackEntityId() == NewEntityId)
                    {
                        UE_LOG(LogRollbackCore, Warning,
                            TEXT("Rollback entity '%s' registered with RollbackEntityId %d, already used by '%s'. Ids must be unique or simulation order is ambiguous."),
                            *GetNameSafe(Entity.GetObject()), NewEntityId, *GetNameSafe(Existing.GetObject()));
                        break;
                    }
                }
            }
        }

        RegisteredEntities.Add(Entity);
        SortRegisteredEntities();
    }

    if (UWorld* World = GetWorld())
    {
        if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
        {
            Net->SetEntityCount(RegisteredEntities.Num());
        }
    }
}

void URollbackManager::UnregisterEntity(TScriptInterface<IRollbackEntity> Entity)
{
    RegisteredEntities.Remove(Entity);
    SortRegisteredEntities();

    if (UWorld* World = GetWorld())
    {
        if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
        {
            Net->SetEntityCount(RegisteredEntities.Num());
        }
    }
}

void URollbackManager::RefreshEntityOrder()
{
    SortRegisteredEntities();
}

void URollbackManager::SortRegisteredEntities()
{
    // FORK: RegisteredEntities used to sit in registration order, i.e. BeginPlay /
    // spawn order, and that array decides both tick order and save order. Nothing
    // guarantees two peers spawn actors in the same order, so the same match could
    // tick the two fighters in opposite orders on the two machines; the first time
    // one entity reads another's state within a frame, they diverge. Order by a
    // stable id supplied by the game instead.
    Algo::Sort(RegisteredEntities, [](const TScriptInterface<IRollbackEntity>& A, const TScriptInterface<IRollbackEntity>& B)
    {
        const IRollbackEntity* EntityA = A.GetInterface();
        const IRollbackEntity* EntityB = B.GetInterface();
        if (!EntityA || !EntityB)
        {
            return EntityA != nullptr;
        }

        const int32 IdA = EntityA->GetRollbackEntityId();
        const int32 IdB = EntityB->GetRollbackEntityId();
        if (IdA != IdB)
        {
            // Unassigned ids sort last so they cannot shuffle entities that do have one.
            if (IdA == INDEX_NONE) { return false; }
            if (IdB == INDEX_NONE) { return true; }
            return IdA < IdB;
        }

        // Tie-break by name so the order is at least reproducible within this
        // process. It is NOT reproducible across peers - RegisterEntity warns when an
        // entity relies on this path.
        return GetNameSafe(A.GetObject()) < GetNameSafe(B.GetObject());
    });
}

bool URollbackManager::BeginNetworkMatch(int32 GameConfigHash, int32 SeedProposal)
{
    UWorld* World = GetWorld();
    URollbackNetSubsystem* Net = World ? World->GetSubsystem<URollbackNetSubsystem>() : nullptr;
    if (!Net)
    {
        LastMatchFailReason = TEXT("no URollbackNetSubsystem in this world");
        UE_LOG(LogRollbackCore, Error, TEXT("Match handshake could not start: %s."), *LastMatchFailReason);
        return false;
    }

    if (MatchState == ERollbackMatchState::WaitingForPeer)
    {
        UE_LOG(LogRollbackCore, Warning, TEXT("BeginNetworkMatch ignored: a match handshake is already running."));
        return false;
    }

    FRollbackMatchConfig Local;
    Local.TickRateHz = FMath::RoundToInt(1.0f / FixedTimeStep);
    Local.MaxRollbackDepthFrames = GetEffectiveMaxRollbackDepth();
    Local.StateFingerprintIntervalFrames = StateFingerprintIntervalFrames;
    Local.InputDelayFrames = InputDelayFrames;
    Local.GameConfigHash = GameConfigHash;
    Local.StartFrame = CurrentFrame;

    // The roster, in simulation order: a different count or a different id anywhere
    // would make the two machines simulate different things from frame 0.
    uint32 IdsHash = 0;
    int32 EntityCount = 0;
    for (const TScriptInterface<IRollbackEntity>& Entity : RegisteredEntities)
    {
        if (const IRollbackEntity* Interface = Entity.GetInterface())
        {
            const int32 Id = Interface->GetRollbackEntityId();
            IdsHash = FCrc::MemCrc32(&Id, sizeof(Id), IdsHash);
            ++EntityCount;
        }
    }
    Local.EntityCount = EntityCount;
    Local.EntityIdsHash = static_cast<int32>(IdsHash);

    // 0 = "pick one for me". Never used by the simulation directly: only the agreed
    // seed (both proposals folded) is.
    Local.SeedProposal = SeedProposal != 0
        ? SeedProposal
        : static_cast<int32>(static_cast<uint32>(FMath::Rand()) ^ (FPlatformTime::Cycles() * 2654435761u));

    FString Error;
    if (!Net->BeginMatchHandshake(Local, Error))
    {
        LastMatchFailReason = Error;
        UE_LOG(LogRollbackCore, Error, TEXT("Match handshake could not start: %s"), *Error);
        return false;
    }

    LastMatchFailReason.Reset();
    MatchState = ERollbackMatchState::WaitingForPeer;
    // The handshake may already be agreed (the peer's config was waiting for us); the
    // poll turns that into Running right away instead of one tick later.
    PollMatchHandshake();
    return true;
}

void URollbackManager::PollMatchHandshake()
{
    if (MatchState != ERollbackMatchState::WaitingForPeer)
    {
        return;
    }

    UWorld* World = GetWorld();
    URollbackNetSubsystem* Net = World ? World->GetSubsystem<URollbackNetSubsystem>() : nullptr;

    FString FailReason;
    if (!Net)
    {
        FailReason = TEXT("the network subsystem went away during the match handshake");
    }
    else
    {
        // The subsystem has its own tick, but the timeout is also checked from here so
        // a manager driven by hand (tests, a game that owns the loop) cannot wait forever.
        Net->TickMatchHandshake();

        switch (Net->GetMatchHandshakeState())
        {
        case ERollbackMatchState::WaitingForPeer:
            return;
        case ERollbackMatchState::Failed:
            FailReason = Net->GetMatchHandshakeFailReason();
            break;
        case ERollbackMatchState::Running:
            if (!Net->IsMatchAgreed())
            {
                // Cancelled/reset behind our back: nothing will ever answer.
                FailReason = TEXT("the match handshake was reset before it finished");
            }
            break;
        }
    }

    if (!FailReason.IsEmpty())
    {
        MatchState = ERollbackMatchState::Failed;
        LastMatchFailReason = FailReason;
        UE_LOG(LogRollbackCore, Error, TEXT("Match start failed: %s"), *FailReason);
        OnMatchStartFailed.Broadcast(FailReason);
        return;
    }

    // Agreed. Every machine jumps to the same frame number: frames before it were
    // never played together, so there is nothing to roll back to (RollbackToFrame
    // refuses it) and the fingerprint cursor and its caches start fresh.
    const FRollbackMatchConfig Agreed = Net->GetAgreedMatchConfig();
    CurrentFrame = Agreed.AgreedStartFrame;
    MatchStartFrame = Agreed.AgreedStartFrame;
    MatchSeed = Agreed.AgreedSeed;
    Accumulator = 0.0;
    NextFingerprintFrame = CurrentFrame;
    LocalStateFingerprints.Reset();
    RemoteStateFingerprints.Reset();
    ComparedFingerprintFrames.Reset();
    DebugScrubFrame = FMath::Max(0, CurrentFrame - DebugLiveFrameLag);
    bNetworkMatch = true;
    MatchState = ERollbackMatchState::Running;
    UE_LOG(LogRollbackCore, Display, TEXT("Match started at frame %d with seed %d."), MatchStartFrame, MatchSeed);
    OnMatchStarted.Broadcast(MatchStartFrame, MatchSeed);
}

void URollbackManager::AdvanceFrame()
{
    // FORK: no frame is consumed before both machines agreed on frame 0, nor after the
    // handshake failed. Verbose, not Warning: a game that ticks AdvanceFrame itself
    // while waiting would flood the log.
    if (MatchState != ERollbackMatchState::Running)
    {
        UE_LOG(LogRollbackCore, Verbose, TEXT("AdvanceFrame skipped: match state is not Running."));
        return;
    }

    const double SimStart = FPlatformTime::Seconds();
    SimulateFrame(CurrentFrame);
    const double SimEnd = FPlatformTime::Seconds();
    const float SimMs = static_cast<float>((SimEnd - SimStart) * 1000.0);

    if (UWorld* World = GetWorld())
    {
        if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
        {
            Net->RecordSimulationTime(SimMs);
        }
    }

    if (bDebugScrubFollowsLive)
    {
        DebugScrubFrame = FMath::Max(0, CurrentFrame - DebugLiveFrameLag);
    }
    CurrentFrame++;

    // FORK: after CurrentFrame moved on, so snapshot S exists for every S < CurrentFrame.
    // Never reached from a rollback replay (that runs SimulateFrame directly), so a
    // correction cannot send a fingerprint of a half-replayed past.
    UpdateStateFingerprints();
}

void URollbackManager::UpdateStateFingerprints()
{
    const int32 Interval = StateFingerprintIntervalFrames;
    UWorld* World = GetWorld();
    URollbackNetSubsystem* Net = World ? World->GetSubsystem<URollbackNetSubsystem>() : nullptr;
    if (Interval <= 0 || !Net || !Net->IsConnectedToPeer())
    {
        // Nothing to compare against. Keep the cursor at the present so connecting
        // late does not make us walk (and count as skipped) every frame played alone.
        NextFingerprintFrame = FMath::Max(NextFingerprintFrame, CurrentFrame);
        return;
    }

    // A frame that stays unconfirmed past the rollback depth can no longer be
    // corrected: the correction was either refused (already reported as a desync) or
    // the input will never arrive. Fingerprinting it would compare a guess.
    const int32 EffectiveDepth = GetEffectiveMaxRollbackDepth();
    const int32 GiveUpAfter = EffectiveDepth > 0 ? EffectiveDepth : 60;

    NextFingerprintFrame = ((FMath::Max(NextFingerprintFrame, 0) + Interval - 1) / Interval) * Interval;

    while (NextFingerprintFrame < CurrentFrame)
    {
        const int32 Candidate = NextFingerprintFrame;

        bool bConfirmed = true;
        for (const auto& Entity : RegisteredEntities)
        {
            if (Entity && !Entity->IsRollbackInputConfirmed(Candidate - 1))
            {
                bConfirmed = false;
                break;
            }
        }

        if (!bConfirmed)
        {
            if (CurrentFrame - Candidate > GiveUpAfter)
            {
                SkippedStateFingerprints++;
                NextFingerprintFrame += Interval;
                continue;
            }
            break; // retry next frame
        }

        // Order-dependent FNV-1a over the per-entity values, in the deterministic
        // entity order. ALL entities must answer, or the frame is dropped whole: a
        // partial hash would cover a different set than the peer's.
        uint32 Combined = 2166136261u;
        bool bAllAvailable = true;
        int32 EntityCount = 0;
        for (const auto& Entity : RegisteredEntities)
        {
            if (!Entity)
            {
                continue;
            }

            uint32 Fingerprint = 0;
            if (!Entity->GetRollbackStateFingerprint(Candidate, Fingerprint))
            {
                bAllAvailable = false;
                break;
            }
            for (int32 Shift = 0; Shift < 32; Shift += 8)
            {
                Combined = (Combined ^ ((Fingerprint >> Shift) & 0xFFu)) * 16777619u;
            }
            ++EntityCount;
        }

        if (bAllAvailable && EntityCount > 0)
        {
            LocalStateFingerprints.Add(Candidate, Combined);
            Net->SendStateFingerprint(Candidate, Combined);
            SentStateFingerprints++;
        }
        else
        {
            SkippedStateFingerprints++;
        }
        NextFingerprintFrame += Interval;
    }

    // Bring in what the peers sent. A frame already compared is ignored (the packets
    // repeat the last few fingerprints for redundancy); the map is bounded.
    TArray<TPair<int32, uint32>> Incoming;
    Net->ConsumeRemoteStateFingerprints(Incoming);
    for (const TPair<int32, uint32>& Remote : Incoming)
    {
        if (!ComparedFingerprintFrames.Contains(Remote.Key) && RemoteStateFingerprints.Num() < 64)
        {
            RemoteStateFingerprints.Add(Remote.Key, Remote.Value);
        }
    }

    for (const TPair<int32, uint32>& Local : LocalStateFingerprints)
    {
        if (bSkipStateFingerprintComparison)
        {
            break;
        }
        const uint32* Remote = RemoteStateFingerprints.Find(Local.Key);
        if (!Remote || ComparedFingerprintFrames.Contains(Local.Key))
        {
            continue;
        }

        ComparedFingerprintFrames.Add(Local.Key);
        if (*Remote == Local.Value)
        {
            ComparedStateFingerprints++;
            continue;
        }

        DesyncCount++;
        LastDesyncFrame = Local.Key;
        UE_LOG(LogRollbackCore, Warning,
            TEXT("State fingerprint mismatch at frame %d: local %08x, remote %08x."), Local.Key, Local.Value, *Remote);
        OnDesyncDetected.Broadcast(Local.Key, TEXT("StateFingerprint"), static_cast<int32>(Local.Value ^ *Remote));
        Net->RecordDesync();
    }

    const int32 Cutoff = CurrentFrame - 8 * Interval;
    for (auto It = LocalStateFingerprints.CreateIterator(); It; ++It)
    {
        if (It.Key() < Cutoff) { It.RemoveCurrent(); }
    }
    for (auto It = RemoteStateFingerprints.CreateIterator(); It; ++It)
    {
        if (It.Key() < Cutoff) { It.RemoveCurrent(); }
    }
    for (auto It = ComparedFingerprintFrames.CreateIterator(); It; ++It)
    {
        if (*It < Cutoff) { It.RemoveCurrent(); }
    }
}

void URollbackManager::SimulateFrame(int32 Frame)
{
    // Both loops walk RegisteredEntities, which SortRegisteredEntities() keeps in a
    // peer-independent order - see there for why that matters.

    // FORK: snapshot BEFORE simulating. The state stored under Frame is the state
    // Frame's input gets applied to (the end of Frame - 1), which is exactly what
    // RollbackToFrame(Frame) has to restore before it replays Frame.
    //
    // Upstream ticked first and saved after, so the snapshot under Frame was the
    // END of Frame - while RollbackToFrame(Frame) still loaded it and replayed from
    // Frame. Every rollback simulated its first frame twice: a fighter moved one
    // extra step per correction, a late input for Frame was applied on top of the
    // state its wrong guess had already produced, and the desync check flagged
    // every replayed frame of a rollback that changed nothing.
    //
    // Saving first also means a frame can always be rolled back to, frame 0
    // included, without inventing a snapshot for "frame -1".
    //
    // Every entity saves before ANY entity ticks: one entity's tick may write
    // another's state (a combat resolver applying hits to fighters), and a snapshot
    // taken after that would already contain part of the frame.
    for (auto& Entity : RegisteredEntities)
    {
        if (Entity)
        {
            Entity->SaveRollbackState(Frame);
            if (bIsReplayingRollback)
            {
                LastRollbackSavedStates++;
            }
        }
    }

    for (auto& Entity : RegisteredEntities)
    {
        if (Entity)
        {
            Entity->RollbackTick(FixedTimeStep, Frame, bIsReplayingRollback);
        }
    }

    // FORK: never draw while replaying. A rollback runs this function once per
    // replayed frame, so the debug boxes for frames already drawn were re-emitted on
    // every correction (the deeper the rollback, the more duplicates), and the
    // drawing itself was charged to the resim loop that has to finish inside one
    // frame. Debug output belongs to the live frame only. The lag now follows
    // DebugLiveFrameLag instead of a hardcoded 5.
    if (bEnableVisualDebugging && !bIsReplayingRollback)
    {
        DrawDebugState(Frame - DebugLiveFrameLag);
    }
}

int32 URollbackManager::GetEffectiveMaxRollbackDepth() const
{
    if (MaxRollbackDepthOverride > 0)
    {
        return MaxRollbackDepthOverride;
    }

    const URollbackCoreSettings* Settings = GetDefault<URollbackCoreSettings>();
    return Settings ? Settings->MaxRollbackDepthFrames : 0;
}

void URollbackManager::CancelRollback(int32 Frame, const FString& Reason)
{
    // FORK: a refused rollback is a desync by definition - this peer is now on a
    // timeline the input says is wrong and cannot correct it - so it goes through
    // the same channels as a checksum mismatch. ChecksumMismatch is 0: there is no
    // checksum to compare, the reason is in EntityName and LastCancelReason.
    CancelledRollbackCount++;
    LastCancelReason = Reason;
    LastCancelledRollbackFrame = Frame;
    DesyncCount++;
    LastDesyncFrame = Frame;

    UE_LOG(LogRollbackCore, Warning,
        TEXT("Rollback to frame %d (current frame %d) cancelled: %s. Nothing was replayed and the present state was kept."),
        Frame, CurrentFrame, *Reason);

    OnDesyncDetected.Broadcast(Frame, Reason, 0);

    if (UWorld* World = GetWorld())
    {
        if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
        {
            Net->RecordDesync();
        }
    }
}

bool URollbackManager::RollbackToFrame(int32 Frame, int32 EarliestMismatchFrame)
{
    if (Frame >= CurrentFrame || Frame < 0) return false;

    // FORK: nothing exists before the agreed start frame (this machine may have a few
    // locally-played snapshots there, the peer has none; replaying from them would
    // desync the two). Cancelled exactly like a too-deep rollback. MatchStartFrame is 0
    // outside a handshaked match, so this never fires offline.
    if (Frame < MatchStartFrame)
    {
        CancelRollback(Frame, TEXT("BeforeMatchStart"));
        return false;
    }

    // FORK: depth limit first, before anything is touched. MaxRollbackDepthFrames
    // existed in the settings but nothing read it, so a stale correction could
    // re-simulate hundreds of frames inside a single tick.
    const int32 MaxDepth = GetEffectiveMaxRollbackDepth();
    if (MaxDepth > 0 && CurrentFrame - Frame > MaxDepth)
    {
        CancelRollback(Frame, TEXT("RollbackTooDeep"));
        return false;
    }

    const double RollbackStart = FPlatformTime::Seconds();

    TMap<FString, TMap<int32, int32>> PreRollbackChecksums;
    for (auto& Entity : RegisteredEntities)
    {
        URollbackStateComponent* StateComp = Cast<URollbackStateComponent>(Entity.GetObject());
        if (!StateComp) continue;

        FString EntityName = StateComp->GetName();
        TMap<int32, int32>& EntityChecksums = PreRollbackChecksums.FindOrAdd(EntityName);
        for (int32 CFrame = Frame; CFrame < CurrentFrame; ++CFrame)
        {
            if (const FRollbackFrameState* State = StateComp->StateBuffer.Find(CFrame))
            {
                // FORK: ComputeChecksum() covers location/rotation/velocity too. The
                // old hash ignored the transform entirely, so the one divergence this
                // comparison exists to catch could not be seen.
                EntityChecksums.Add(CFrame, static_cast<int32>(State->ComputeChecksum()));
            }
        }
    }

    // FORK: every entity must restore Frame, or the rollback is cancelled. An entity
    // that cannot (its history no longer reaches that far) used to be skipped with a
    // log line, and the replay then ran on top of the present state: every frame
    // from Frame on was simulated a second time for that entity.
    //
    // Entities load one after the other, so when the Nth one refuses the first N-1
    // are already rewound. To put them back, the present is snapshotted first:
    // SaveRollbackState(CurrentFrame) stores the state at the START of CurrentFrame,
    // which is exactly what the next SimulateFrame(CurrentFrame) would save anyway,
    // so a later LoadRollbackState(CurrentFrame) returns every entity to now. The
    // snapshot is overwritten by that same SimulateFrame, so it never outlives the
    // attempt as anything but a duplicate of what is about to be written.
    for (auto& Entity : RegisteredEntities)
    {
        if (Entity)
        {
            Entity->SaveRollbackState(CurrentFrame);
        }
    }

    int32 RestoredStates = 0;
    FString FailedEntityName;
    for (auto& Entity : RegisteredEntities)
    {
        if (!Entity)
        {
            continue;
        }

        // The snapshot under Frame is the state at the START of Frame (see
        // SimulateFrame), so restoring it and replaying from Frame re-simulates
        // Frame exactly once - with whatever corrected input now sits in the buffer.
        if (!Entity->LoadRollbackState(Frame))
        {
            FailedEntityName = GetNameSafe(Entity.GetObject());
            break;
        }
        RestoredStates++;
    }

    if (!FailedEntityName.IsEmpty())
    {
        for (auto& Entity : RegisteredEntities)
        {
            if (Entity && !Entity->LoadRollbackState(CurrentFrame))
            {
                UE_LOG(LogRollbackCore, Warning,
                    TEXT("Entity '%s' could not return to the present (frame %d) after a cancelled rollback."),
                    *GetNameSafe(Entity.GetObject()), CurrentFrame);
            }
        }

        CancelRollback(Frame, FailedEntityName);
        return false;
    }

    RollbackCount++;
    LastRollbackFrame = Frame;
    LastRollbackEndFrame = CurrentFrame;
    LastRollbackFramesReplayed = CurrentFrame - Frame;
    LastRollbackRestoredStates = RestoredStates;
    LastRollbackSavedStates = 0;

    bIsReplayingRollback = true;
    for (int32 SimFrame = Frame; SimFrame < CurrentFrame; ++SimFrame)
    {
        SimulateFrame(SimFrame);

        // The snapshot re-saved for SimFrame depends only on inputs BEFORE SimFrame,
        // so every frame up to and including EarliestMismatchFrame must reproduce
        // the original run. Stopping strictly before it stays conservative by one
        // frame; it can never flag a frame whose input really changed.
        if (EarliestMismatchFrame < 0 || SimFrame < EarliestMismatchFrame)
        {
            for (auto& Entity : RegisteredEntities)
            {
                URollbackStateComponent* StateComp = Cast<URollbackStateComponent>(Entity.GetObject());
                if (!StateComp) continue;

                FString EntityName = StateComp->GetName();
                const TMap<int32, int32>* EntityChecksums = PreRollbackChecksums.Find(EntityName);
                if (!EntityChecksums) continue;

                const int32* PreChecksum = EntityChecksums->Find(SimFrame);
                if (!PreChecksum) continue;

                if (const FRollbackFrameState* State = StateComp->StateBuffer.Find(SimFrame))
                {
                    const int32 PostChecksum = static_cast<int32>(State->ComputeChecksum());
                    if (PostChecksum != *PreChecksum)
                    {
                        DesyncCount++;
                        LastDesyncFrame = SimFrame;
                        OnDesyncDetected.Broadcast(SimFrame, EntityName, PostChecksum ^ (*PreChecksum));

                        if (UWorld* World = GetWorld())
                        {
                            if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
                            {
                                Net->RecordDesync();
                            }
                        }
                    }
                }
            }
        }
    }
    bIsReplayingRollback = false;

    const double RollbackEnd = FPlatformTime::Seconds();
    const float RollbackMs = static_cast<float>((RollbackEnd - RollbackStart) * 1000.0);

    if (UWorld* World = GetWorld())
    {
        if (URollbackNetSubsystem* Net = World->GetSubsystem<URollbackNetSubsystem>())
        {
            Net->RecordRollbackTime(RollbackMs, CurrentFrame - Frame);
        }
    }

    return true;
}

void URollbackManager::DrawDebugState(int32 Frame)
{
    UWorld* World = GetWorld();
    if (!World) return;

    for (auto& Entity : RegisteredEntities)
    {
        URollbackStateComponent* StateComp = Cast<URollbackStateComponent>(Entity.GetObject());
        if (StateComp && StateComp->StateBuffer.Contains(Frame))
        {
            FRollbackFrameState& State = StateComp->StateBuffer[Frame];
            DrawDebugBox(World, State.Location, FVector(50.f), State.Rotation, FColor::Cyan, false, 1.0f, 0, 2.f);
        }
    }
}

TArray<FRollbackDebugFrameRecord> URollbackManager::GetDebugFrameRecords(int32 Frame) const
{
    TArray<FRollbackDebugFrameRecord> Records;

    for (const TScriptInterface<IRollbackEntity>& Entity : RegisteredEntities)
    {
        const URollbackStateComponent* StateComp = Cast<URollbackStateComponent>(Entity.GetObject());
        if (!StateComp)
        {
            continue;
        }

        FRollbackDebugFrameRecord Record;
        Record.Frame = Frame;
        if (const AActor* Owner = StateComp->GetOwner())
        {
            Record.EntityName = Owner->GetName();
        }
        else
        {
            Record.EntityName = StateComp->GetName();
        }

        Record.Input = StateComp->GetInputForFrame(Frame);
        if (const FRollbackFrameState* State = StateComp->StateBuffer.Find(Frame))
        {
            Record.bStateAvailable = true;
            Record.Location = State->Location;
            Record.Rotation = State->Rotation.Rotator();
            Record.Velocity = State->Velocity;
            Record.SavedByteCount = State->ActorData.Num();
            // FORK: same transform-aware checksum the desync check uses, so the debug
            // panel and the detector can never disagree about a frame.
            Record.SavedChecksum = static_cast<int32>(State->ComputeChecksum());
        }

        Records.Add(MoveTemp(Record));
    }

    return Records;
}

TArray<int32> URollbackManager::GetAvailableDebugFrames() const
{
    TSet<int32> UniqueFrames;
    for (const TScriptInterface<IRollbackEntity>& Entity : RegisteredEntities)
    {
        const URollbackStateComponent* StateComp = Cast<URollbackStateComponent>(Entity.GetObject());
        if (!StateComp)
        {
            continue;
        }

        for (const TPair<int32, FRollbackFrameState>& StatePair : StateComp->StateBuffer)
        {
            UniqueFrames.Add(StatePair.Key);
        }
    }

    TArray<int32> Frames = UniqueFrames.Array();
    Algo::Sort(Frames);
    return Frames;
}

int32 URollbackManager::GetOldestAvailableDebugFrame() const
{
    const TArray<int32> Frames = GetAvailableDebugFrames();
    return Frames.Num() > 0 ? Frames[0] : -1;
}

int32 URollbackManager::GetNewestAvailableDebugFrame() const
{
    const TArray<int32> Frames = GetAvailableDebugFrames();
    return Frames.Num() > 0 ? Frames.Last() : -1;
}

bool URollbackManager::SetDebugScrubFrame(int32 Frame)
{
    const int32 OldestFrame = GetOldestAvailableDebugFrame();
    const int32 NewestFrame = GetNewestAvailableDebugFrame();
    if (OldestFrame < 0 || NewestFrame < 0)
    {
        DebugScrubFrame = -1;
        return false;
    }

    DebugScrubFrame = FMath::Clamp(Frame, OldestFrame, NewestFrame);
    bDebugScrubFollowsLive = false;
    return DebugScrubFrame == Frame;
}

bool URollbackManager::StepDebugScrubFrame(int32 FrameDelta)
{
    const int32 BaseFrame = DebugScrubFrame >= 0 ? DebugScrubFrame : GetNewestAvailableDebugFrame();
    if (BaseFrame < 0)
    {
        return false;
    }

    return SetDebugScrubFrame(BaseFrame + FrameDelta);
}

void URollbackManager::SetDebugScrubFollowLive(bool bInFollowLive)
{
    bDebugScrubFollowsLive = bInFollowLive;
    if (bDebugScrubFollowsLive)
    {
        DebugScrubFrame = FMath::Max(0, CurrentFrame - DebugLiveFrameLag);
    }
}

static FAutoConsoleCommandWithWorld CVarSpawnRollbackDemo(
    TEXT("Rollback.SpawnDemo"),
    TEXT("Spawns the Rollback Core Spectacular Demo Environment"),
    FConsoleCommandWithWorldDelegate::CreateLambda([](UWorld* World)
    {
        if (World)
        {
            World->SpawnActor<ARollbackDemoEnvironment>(FVector(0,0,100), FRotator::ZeroRotator);
        }
    })
);
