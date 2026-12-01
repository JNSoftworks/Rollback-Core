// Copyright (c) 2026 GregOrigin. MIT Licensed - see LICENSE for details.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Wire format carries quantized integer axes (packet version 2) and the packet-loss
// simulator is seeded; see the "FORK:" notes in RollbackNetSubsystem.cpp.

#pragma once

#include "CoreMinimal.h"
#include "Containers/Ticker.h"
#include "Math/RandomStream.h"
#include "Subsystems/WorldSubsystem.h"
#include "RollbackNetTypes.h"
#include "RollbackNetSubsystem.generated.h"

class FInternetAddr;
class FSocket;
class ISocketSubsystem;
class URollbackStateComponent;

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FRollbackTransportConnectedSignature, const FString&, RemoteEndpoint);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FRollbackTransportErrorSignature, const FString&, ErrorMessage);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_ThreeParams(FRollbackRemoteInputReceivedSignature, int32, PlayerId, int32, Frame, FRollbackInput, Input);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FRollbackPeerDisconnectedSignature, int32, PlayerId, const FString&, Reason);
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FRollbackPeerMaxRetriesSignature, int32, PlayerId, int32, FailedSequence);

UCLASS()
class ROLLBACKCORE_API URollbackNetSubsystem : public UWorldSubsystem
{
    GENERATED_BODY()

public:
    virtual void Initialize(FSubsystemCollectionBase& Collection) override;
    virtual void Deinitialize() override;

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    bool StartUdpPeer(const FRollbackTransportConfig& InConfig, FString& OutError);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    void StopTransport();

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    bool ConnectToPeer(int32 PlayerId, const FString& RemoteHost, int32 RemotePort, FString& OutError);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    void DisconnectPeer(int32 PlayerId);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    bool SendInputFrame(int32 PlayerId, int32 Frame, FRollbackInput Input, bool bReliable);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    bool ConsumeRemoteInput(int32 PlayerId, int32 Frame, FRollbackInput& OutInput) const;

    // FORK: highest frame of this REMOTE player received with no gap before it, or
    // INDEX_NONE if nothing has arrived. It is also what we tell the sender so it can
    // re-send everything after it.
    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    int32 GetContiguousRemoteFrame(int32 PlayerId) const;

    // FORK: debug/test helper. The next PacketCount packets this subsystem would put
    // on the wire (any type, any peer, reliable resends included) are dropped and
    // counted in Stats.PacketsDroppedBySimulation, even with bEnablePacketLossSimulation
    // off. Simulates a Wi-Fi hiccup longer than the redundancy window.
    UFUNCTION(BlueprintCallable, Category = "Rollback|Network|Debug", meta = (DevelopmentOnly))
    void SimulateOutgoingBurstLoss(int32 PacketCount);

    /**
     * FORK: sends this machine's combined state fingerprint of Frame to every
     * connected peer, unreliably. Each packet carries the LAST 4 fingerprints sent
     * (redundancy instead of reliability: a lost one is simply never compared).
     * Called by URollbackManager; see StateFingerprintIntervalFrames.
     */
    void SendStateFingerprint(int32 Frame, uint32 Fingerprint);

    /** FORK: hands over (and clears) the fingerprints received from peers. Duplicates are possible. */
    void ConsumeRemoteStateFingerprints(TArray<TPair<int32, uint32>>& Out);

    /**
     * FORK: starts the match-start handshake. Sends Local (the proposal) to every
     * connected peer, reliably, and waits until every peer accepted it AND we accepted
     * every peer's, which needs identical compared fields (see FRollbackMatchConfig).
     * Fails (false + OutError) without a running transport or with no peer.
     * A config that a peer sent BEFORE this call is kept and evaluated now, so the
     * two machines may call Begin in any order. Poll GetMatchHandshakeState();
     * URollbackManager::BeginNetworkMatch wraps all of it for a game.
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback|Network|Match")
    bool BeginMatchHandshake(const FRollbackMatchConfig& Local, FString& OutError);

    /** FORK: WaitingForPeer while a handshake runs, Failed after one failed, Running otherwise (agreed, or none was started). */
    UFUNCTION(BlueprintPure, Category = "Rollback|Network|Match")
    ERollbackMatchState GetMatchHandshakeState() const { return MatchHandshakeState; }

    /** FORK: true once a handshake ended in agreement (GetAgreedMatchConfig is then valid). */
    UFUNCTION(BlueprintPure, Category = "Rollback|Network|Match")
    bool IsMatchAgreed() const { return bMatchAgreed; }

    /** FORK: the local config with AgreedStartFrame and AgreedSeed filled in. Only meaningful when IsMatchAgreed(). */
    UFUNCTION(BlueprintPure, Category = "Rollback|Network|Match")
    FRollbackMatchConfig GetAgreedMatchConfig() const { return AgreedMatchConfig; }

    UFUNCTION(BlueprintPure, Category = "Rollback|Network|Match")
    FString GetMatchHandshakeFailReason() const { return MatchFailReason; }

    /** FORK: abandons a running handshake (state Failed, reason "cancelled"); forgets an agreed or failed one (back to Running / not agreed). */
    UFUNCTION(BlueprintCallable, Category = "Rollback|Network|Match")
    void CancelMatchHandshake();

    /**
     * FORK: time-driven part of the handshake (timeout, proposals owed to peers that
     * connected after Begin). Run by the subsystem tick and by URollbackManager::
     * PollMatchHandshake, so a test that drives frames by hand can call either.
     */
    void TickMatchHandshake();

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    void BufferRemoteInputForRollback(int32 PlayerId, int32 Frame, FRollbackInput Input);

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network")
    void ApplyBufferedInputsToState(URollbackStateComponent* StateComponent, int32 PlayerId, int32 FromFrame, int32 ToFrame, bool& bOutChanged, int32& OutEarliestChangedFrame);

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    bool IsTransportRunning() const { return Socket != nullptr; }

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    bool IsConnectedToPeer() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    FRollbackTransportStats GetTransportStats() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    FString GetRemoteEndpointString() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    FString GetLocalEndpointString() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    TArray<int32> GetConnectedPeerIds() const;

    UFUNCTION(BlueprintPure, Category = "Rollback|Network")
    TArray<FRollbackPeerInfo> GetAllPeerInfo() const;

    UFUNCTION(BlueprintCallable, Category = "Rollback|Network|Debug", meta = (DevelopmentOnly))
    void FlushTransport();

    UFUNCTION(BlueprintPure, Category = "Rollback|Performance")
    FRollbackPerformanceStats GetPerformanceStats() const { return PerfStats; }

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Network")
    FRollbackTransportConnectedSignature OnTransportConnected;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Network")
    FRollbackTransportErrorSignature OnTransportError;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Network")
    FRollbackRemoteInputReceivedSignature OnRemoteInputReceived;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Network")
    FRollbackPeerDisconnectedSignature OnPeerDisconnected;

    UPROPERTY(BlueprintAssignable, Category = "Rollback|Network")
    FRollbackPeerMaxRetriesSignature OnPeerMaxRetriesExceeded;

private:
    struct FPendingReliablePacket
    {
        TArray<uint8> Payload;
        TSharedPtr<FInternetAddr> Destination;
        double LastSentSeconds = 0.0;
        int32 SendAttempts = 0;
    };

    struct FDelayedPacket
    {
        TArray<uint8> Payload;
        TSharedPtr<FInternetAddr> Endpoint;
        double ReleaseSeconds = 0.0;
    };

    struct FNetworkInputFrame
    {
        int32 PlayerId = 0;
        int32 Frame = 0;
        FRollbackInput Input;
    };

    struct FRemotePeer
    {
        int32 PlayerId = -1;
        TSharedPtr<FInternetAddr> Endpoint;
        bool bConnected = false;
        uint32 NextOutgoingSequence = 1;
        uint32 HighestContiguousReceivedSequence = 0;
        bool bAckDirty = false;
        TMap<uint32, FPendingReliablePacket> PendingReliable;
        TSet<uint32> ReceivedSequences;
        double LastActivityTime = 0.0;
        float LastRoundTripMs = 0.0f;
        int32 PacketsSentToPeer = 0;
        int32 PacketsReceivedFromPeer = 0;
        double LastHeartbeatSentTime = 0.0;
        // FORK: per LOCAL player id, the highest contiguous frame THIS peer confirmed
        // (from the input-ack block of its packets). Only ever moves forward.
        TMap<int32, int32> AckedLocalFrame;

        // FORK: match handshake bookkeeping of THIS peer. MatchConfig is the last one
        // it sent (kept even before BeginMatchHandshake); the flags are per handshake.
        bool bHasMatchConfig = false;
        FRollbackMatchConfig MatchConfig;
        bool bSentMatchProposal = false;
        bool bSentMatchAccept = false;
        bool bSentMatchReject = false;
        bool bMatchPeerAccepted = false;
    };

    bool TickFunction(float DeltaTime);
    void PumpSocket(double NowSeconds);
    void ProcessIncomingPayload(const TArray<uint8>& Payload, TSharedRef<FInternetAddr> Sender, double NowSeconds);
    void ReleaseDelayedIncoming(double NowSeconds);
    void ReleaseDelayedOutgoing(double NowSeconds);
    void ResendReliablePackets(double NowSeconds);
    void CheckPeerTimeouts(double NowSeconds);
    void SendHeartbeats(double NowSeconds);

    bool SendHello(FRemotePeer& Peer);
    bool SendHeartbeat(FRemotePeer& Peer);
    bool SendAck(FRemotePeer& Peer);
    bool SendInputPacket(FRemotePeer& Peer, const TArray<FNetworkInputFrame>& InputFrames, bool bReliable);
    bool SendPacket(FRemotePeer& Peer, uint8 PacketType, const TArray<FNetworkInputFrame>& InputFrames, bool bReliable, const TArray<TPair<int32, uint32>>* Fingerprints = nullptr, const FRollbackMatchConfig* MatchConfig = nullptr, uint8 MatchStatus = 0);

    // FORK: match handshake plumbing (see BeginMatchHandshake).
    bool SendMatchConfig(FRemotePeer& Peer, uint8 MatchStatus);
    void EvaluateMatchHandshake();
    void FailMatchHandshake(const FString& Reason);
    void ResetPeerMatchState();
    bool SendRawPacket(const TArray<uint8>& Payload, TSharedRef<FInternetAddr> Destination, bool bApplySimulation);
    bool SendRawPacketNow(const TArray<uint8>& Payload, const FInternetAddr& Destination);

    void MarkSequenceReceived(FRemotePeer& Peer, uint32 Sequence);
    void RemoveAckedPackets(FRemotePeer& Peer, uint32 AckSequence, double NowSeconds);
    void CacheRemoteInput(int32 PlayerId, int32 Frame, const FRollbackInput& Input);
    void AdvanceContiguousRemoteFrame(int32 PlayerId, int32 LowestFrameInPacket);

    // FORK: true if Peer may send inputs for PlayerId (see the .cpp for the rule).
    bool ClaimRemotePlayerForPeer(const FRemotePeer& Peer, int32 PlayerId);

    FRemotePeer* FindPeerByEndpoint(const FInternetAddr& Addr);
    FRemotePeer* FindPeerByPlayerId(int32 PlayerId);

    bool ResolveEndpoint(const FString& Host, int32 Port, TSharedPtr<FInternetAddr>& OutEndpoint, FString& OutError) const;

    void UpdatePerformanceStats(double NowSeconds);

public:
    void RecordSimulationTime(float Ms);
    void RecordRollbackTime(float Ms, int32 DepthFrames);
    void RecordSerializeTime(float Ms, int32 StateBytes);
    void RecordDesync();
    void SetEntityCount(int32 Count);

private:
    FRollbackTransportConfig Config;
    FRollbackTransportStats Stats;
    FRollbackPerformanceStats PerfStats;
    FSocket* Socket = nullptr;
    ISocketSubsystem* SocketSubsystem = nullptr;
    TArray<FRemotePeer> Peers;

    /**
     * FORK: dedicated seeded stream for the loss/latency simulator, so a repro of a
     * netcode bug drops the same packets every run. Never used for anything the
     * simulation depends on.
     */
    FRandomStream PacketSimulationStream;

    TMap<int32, TMap<int32, FRollbackInput>> RemoteInputBuffer;
    /**
     * FORK: the history of inputs we SENT is keyed by player first, then frame, like
     * RemoteInputBuffer. It used to be keyed by frame alone, so two local fighters
     * (two players on one PC, or a human plus a bot) overwrote each other and the
     * redundant frames of every packet went out with one player's id and the other
     * player's input - the peer saw a false correction every other frame. The keys
     * of this map are also the set of player ids this machine owns locally.
     */
    TMap<int32, TMap<int32, FRollbackInput>> LocalInputHistory;

    /**
     * FORK: player id -> endpoint of the peer that first sent inputs for it. There is
     * no explicit id assignment on the wire (a peer's PlayerId from ConnectToPeer is a
     * label, it is not what its packets carry), so ownership is learned from the first
     * accepted packet. See ClaimRemotePlayerForPeer.
     */
    TMap<int32, FString> RemotePlayerOwners;

    // FORK: per REMOTE player id, highest frame received with no gap (see
    // GetContiguousRemoteFrame). Absent until the first accepted entry arrives.
    TMap<int32, int32> ContiguousRemoteFrame;

    // FORK: last 4 state fingerprints we sent (newest last), re-sent in every fingerprint packet.
    TArray<TPair<int32, uint32>> RecentLocalFingerprints;

    // FORK: fingerprints received and not yet consumed by the manager. Bounded.
    TArray<TPair<int32, uint32>> PendingRemoteFingerprints;

    // FORK: match handshake state of this machine (see BeginMatchHandshake).
    ERollbackMatchState MatchHandshakeState = ERollbackMatchState::Running;
    bool bMatchHandshakeActive = false;
    bool bMatchAgreed = false;
    FRollbackMatchConfig LocalMatchConfig;
    FRollbackMatchConfig AgreedMatchConfig;
    FString MatchFailReason;
    double MatchHandshakeStartSeconds = 0.0;
    float MatchHandshakeTimeoutSeconds = 10.0f;

    // FORK: endpoints already warned about a packet-version mismatch (log once per endpoint).
    TSet<FString> VersionWarnedEndpoints;

    // FORK: packets still to be dropped by SimulateOutgoingBurstLoss.
    int32 BurstLossPacketsRemaining = 0;
    TArray<FDelayedPacket> DelayedIncomingPackets;
    TArray<FDelayedPacket> DelayedOutgoingPackets;

    FTSTicker::FDelegateHandle TickHandle;

    static constexpr int32 PerfHistorySize = 60;
    TArray<float> PerfSimulationTimes;
    TArray<float> PerfRollbackTimes;
    TArray<float> PerfSerializeTimes;
    TArray<int32> PerfStateSizes;
    double PerfLastBandwidthTime = 0.0;
    int32 PerfBytesSentLastWindow = 0;
    int32 PerfBytesReceivedLastWindow = 0;
    TArray<int32> PerfRollbackFrameTimestamps;
};
