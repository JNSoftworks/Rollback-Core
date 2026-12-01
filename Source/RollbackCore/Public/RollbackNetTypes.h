// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).

#pragma once

#include "CoreMinimal.h"
#include "RollbackStateComponent.h"
#include "RollbackNetTypes.generated.h"

// FORK: state of the match-start handshake (URollbackNetSubsystem::BeginMatchHandshake,
// URollbackManager::BeginNetworkMatch). Running is the default and the only state an
// offline game or a game that never starts a handshake ever sees: the simulation
// free-runs exactly as before. WaitingForPeer freezes the simulation until both
// machines agreed on the match configuration; Failed keeps it frozen for good and
// carries a readable reason (a configuration that differs between the two machines
// would otherwise show up much later as a desync nobody can explain).
UENUM(BlueprintType)
enum class ERollbackMatchState : uint8
{
    Running,
    WaitingForPeer,
    Failed,
};

/**
 * FORK: what two machines must agree on before frame 0 of a networked match.
 * Every field except StartFrame and SeedProposal is COMPARED: any difference refuses
 * the match, naming each differing field (DescribeMismatch). StartFrame and
 * SeedProposal are COMBINED instead of compared (the agreed values are the output
 * fields at the bottom), so there is no host/client role: both machines compute the
 * same result from the same two proposals.
 *
 * Everything is int32 on the wire and in Blueprint; the two hashes are uint32 values
 * stored as int32 (bit pattern preserved).
 */
USTRUCT(BlueprintType)
struct ROLLBACKCORE_API FRollbackMatchConfig
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 TickRateHz = 60;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 MaxRollbackDepthFrames = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 StateFingerprintIntervalFrames = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 InputDelayFrames = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 EntityCount = 0;

    /** CRC of the registered entity ids in simulation order: same set of fighters/entities on both sides. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 EntityIdsHash = 0;

    /** Game-defined extra (character, stage, rules...). 0 = unused. Compared like the rest. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 GameConfigHash = 0;

    /** This machine's proposal for the first frame of the match; the agreed one is the max of all proposals. NOT compared. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 StartFrame = 0;

    /** This machine's proposal for the match seed; the agreed seed folds every proposal. NOT compared. */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Match")
    int32 SeedProposal = 0;

    /** Output of the handshake (not sent on the wire): the frame every machine starts the match at. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Match")
    int32 AgreedStartFrame = 0;

    /** Output of the handshake (not sent on the wire): the match seed, identical on every machine. */
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Match")
    int32 AgreedSeed = 0;

    /**
     * Empty when Local and Remote are compatible; otherwise a readable reason naming
     * EVERY differing compared field with both values, e.g.
     * "InputDelayFrames differs (local 2, remote 3)".
     */
    static FString DescribeMismatch(const FRollbackMatchConfig& Local, const FRollbackMatchConfig& Remote);
};

USTRUCT(BlueprintType)
struct FRollbackTransportConfig
{
    GENERATED_BODY()

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    int32 LocalPort = 7777;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    FString RemoteHost;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    int32 RemotePort = 7778;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    FName SocketSubsystemName = NAME_None;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    int32 SendBufferBytes = 2 * 1024 * 1024;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    int32 ReceiveBufferBytes = 2 * 1024 * 1024;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    int32 MaxPacketBytes = 1200;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network", meta = (ClampMin = "0", ClampMax = "32"))
    int32 InputRedundancyFrames = 8;

    // FORK: cap on the input entries ONE packet carries toward one peer when it
    // re-sends everything the peer has not confirmed yet (see SendInputFrame). It must
    // stay under the receiver's 64-entry limit and under MaxPacketBytes (each entry is
    // 18 bytes); SendInputFrame also lowers it further if MaxPacketBytes is small.
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network", meta = (ClampMin = "1", ClampMax = "60"))
    int32 MaxResendFrames = 32;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network", meta = (ClampMin = "0.01", ClampMax = "2.0"))
    float ResendAfterSeconds = 0.08f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network")
    bool bAcceptFirstRemotePeer = true;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network", meta = (ClampMin = "1", ClampMax = "8"))
    int32 MaxPeers = 4;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Reliability", meta = (ClampMin = "1", ClampMax = "100"))
    int32 MaxReliableRetryCount = 20;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Reliability", meta = (ClampMin = "1.0", ClampMax = "120.0"))
    float PeerTimeoutSeconds = 10.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Reliability", meta = (ClampMin = "0.1", ClampMax = "30.0"))
    float HeartbeatIntervalSeconds = 2.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Packet Loss")
    bool bEnablePacketLossSimulation = false;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Packet Loss", meta = (ClampMin = "0", ClampMax = "100"))
    float SimulatedOutgoingPacketLossPercent = 0.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Packet Loss", meta = (ClampMin = "0", ClampMax = "100"))
    float SimulatedIncomingPacketLossPercent = 0.0f;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Packet Loss", meta = (ClampMin = "0", ClampMax = "2000"))
    int32 SimulatedMinLatencyMs = 0;

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Packet Loss", meta = (ClampMin = "0", ClampMax = "2000"))
    int32 SimulatedMaxLatencyMs = 0;

    /**
     * FORK: seed for the loss/latency simulator. It used to draw from the global
     * unseeded RNG, so a rollback bug that only showed up under a particular drop
     * pattern could not be reproduced twice. With a fixed seed the same run drops the
     * same packets; change the seed to explore a different pattern.
     */
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Network|Packet Loss")
    int32 PacketSimulationSeed = 0x52424350;
};

USTRUCT(BlueprintType)
struct FRollbackTransportStats
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PacketsSent = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PacketsReceived = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PacketsResent = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PacketsDroppedBySimulation = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 BytesSent = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 BytesReceived = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 LastSentSequence = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 LastReceivedSequence = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 LastAckedSequence = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PendingReliablePackets = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 LastReceivedFrame = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    float LastRoundTripMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 ConnectedPeerCount = 0;

    // FORK: input packets that carried at least one entry for a player id the sending
    // peer does not own (one of our own local players, or one another peer already
    // sent for). Those entries are discarded, never stored.
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 RejectedForeignPlayerPackets = 0;

    // FORK: input entries sent that were older than the plain redundancy window, i.e.
    // frames re-sent because the peer had not confirmed them (the burst-loss path).
    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 InputFramesResent = 0;
};

USTRUCT(BlueprintType)
struct FRollbackPeerInfo
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PlayerId = -1;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    FString EndpointString;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    bool bIsConnected = false;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    float LastActivitySecondsAgo = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    float RoundTripMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PacketsSentToPeer = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Network")
    int32 PacketsReceivedFromPeer = 0;
};

USTRUCT(BlueprintType)
struct FRollbackPerformanceStats
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float AvgSimulationTimeMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float MaxSimulationTimeMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float AvgRollbackTimeMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float MaxRollbackTimeMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 RollbacksInLastSecond = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float AvgStateSnapshotBytes = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float AvgStateSerializeTimeMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float MaxStateSerializeTimeMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float BytesSentPerSecond = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float BytesReceivedPerSecond = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 ConnectedPeerCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 RegisteredEntityCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 MaxRollbackDepthFrames = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 TotalRollbackCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 DesyncCount = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    float AvgFrameBudgetMs = 0.0f;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 FramesSimulated = 0;

    UPROPERTY(BlueprintReadOnly, Category = "Rollback|Performance")
    int32 FramesWithRollback = 0;
};
