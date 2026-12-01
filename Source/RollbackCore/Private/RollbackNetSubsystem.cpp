// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Quantized wire format (packet version 2) and a seeded packet-loss simulator; see
// the "FORK:" notes below.

#include "RollbackNetSubsystem.h"
#include "RollbackCore.h"
#include "RollbackCoreSettings.h"
#include "RollbackStateComponent.h"

#include "AddressInfoTypes.h"
#include "Engine/World.h"
#include "Misc/ScopeExit.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SocketSubsystem.h"
#include "Sockets.h"

namespace RollbackNet
{
    static constexpr uint32 PacketMagic = 0x52424350; // RBCP

    // FORK: bumped 1 -> 2. Input axes now travel as quantized int16 instead of float,
    // so a peer running the old format must be rejected by the version check rather
    // than silently misreading the payload.
    // FORK: bumped 2 -> 3. Every packet now ends with an input-ack block (uint8 count,
    // then count x (int32 player id, int32 contiguous frame)), so a v2 peer would read
    // the block as garbage or never confirm anything; reject it at the version check.
    // FORK: bumped 3 -> 4. New packet type MatchConfig (6) for the match-start handshake.
    // A v3 peer would silently ignore type 6, so the handshake would just hang until its
    // timeout with no hint why; the version check turns that into a clear "update both
    // games" message instead (see the once-per-endpoint warning in ProcessIncomingPayload).
    static constexpr uint8 PacketVersion = 4;

    enum class EWirePacketType : uint8
    {
        Hello = 1,
        Input = 2,
        Ack = 3,
        Heartbeat = 4,
        // FORK: carries the state fingerprint block after the input-ack block.
        StateFingerprint = 5,
        // FORK: carries a match-config block after the input-ack block: uint8 status
        // (EMatchStatus) then the nine int32 fields of FRollbackMatchConfig. Reliable.
        MatchConfig = 6,
    };

    // FORK: status byte of a MatchConfig packet.
    enum class EMatchStatus : uint8
    {
        Proposal = 0, // "this is my config"
        Accept = 1,   // "this is my config, and yours matches it"
        Reject = 2,   // "this is my config, and yours does NOT match it"
    };

    // FORK: wire layout of the compared + proposed fields. The agreed output fields
    // (AgreedStartFrame / AgreedSeed) are derived on each machine and never sent.
    static void SerializeMatchConfig(FArchive& Ar, FRollbackMatchConfig& Config)
    {
        Ar << Config.TickRateHz;
        Ar << Config.MaxRollbackDepthFrames;
        Ar << Config.StateFingerprintIntervalFrames;
        Ar << Config.InputDelayFrames;
        Ar << Config.EntityCount;
        Ar << Config.EntityIdsHash;
        Ar << Config.GameConfigHash;
        Ar << Config.StartFrame;
        Ar << Config.SeedProposal;
    }
}

FString FRollbackMatchConfig::DescribeMismatch(const FRollbackMatchConfig& Local, const FRollbackMatchConfig& Remote)
{
    // FORK: StartFrame and SeedProposal are deliberately absent: they are combined
    // (max / folded hash), not compared.
    TArray<FString> Differences;
    auto Check = [&Differences](const TCHAR* Name, int32 LocalValue, int32 RemoteValue)
    {
        if (LocalValue != RemoteValue)
        {
            Differences.Add(FString::Printf(TEXT("%s differs (local %d, remote %d)"), Name, LocalValue, RemoteValue));
        }
    };
    Check(TEXT("TickRateHz"), Local.TickRateHz, Remote.TickRateHz);
    Check(TEXT("MaxRollbackDepthFrames"), Local.MaxRollbackDepthFrames, Remote.MaxRollbackDepthFrames);
    Check(TEXT("StateFingerprintIntervalFrames"), Local.StateFingerprintIntervalFrames, Remote.StateFingerprintIntervalFrames);
    Check(TEXT("InputDelayFrames"), Local.InputDelayFrames, Remote.InputDelayFrames);
    Check(TEXT("EntityCount"), Local.EntityCount, Remote.EntityCount);
    Check(TEXT("EntityIdsHash"), Local.EntityIdsHash, Remote.EntityIdsHash);
    Check(TEXT("GameConfigHash"), Local.GameConfigHash, Remote.GameConfigHash);
    return FString::Join(Differences, TEXT("; "));
}

void URollbackNetSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
    Super::Initialize(Collection);
    TickHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateUObject(this, &URollbackNetSubsystem::TickFunction));
    PerfLastBandwidthTime = FPlatformTime::Seconds();
}

void URollbackNetSubsystem::Deinitialize()
{
    FTSTicker::GetCoreTicker().RemoveTicker(TickHandle);
    StopTransport();
    Super::Deinitialize();
}

bool URollbackNetSubsystem::StartUdpPeer(const FRollbackTransportConfig& InConfig, FString& OutError)
{
    StopTransport();

    Config = InConfig;
    Stats = FRollbackTransportStats();
    PerfStats = FRollbackPerformanceStats();
    Peers.Reset();
    RemoteInputBuffer.Reset();
    LocalInputHistory.Reset();
    RemotePlayerOwners.Reset();
    ContiguousRemoteFrame.Reset();
    BurstLossPacketsRemaining = 0;
    DelayedIncomingPackets.Reset();
    DelayedOutgoingPackets.Reset();
    PerfSimulationTimes.Reset();
    PerfRollbackTimes.Reset();
    PerfSerializeTimes.Reset();
    PerfStateSizes.Reset();
    PerfBytesSentLastWindow = 0;
    PerfBytesReceivedLastWindow = 0;
    PerfLastBandwidthTime = FPlatformTime::Seconds();
    PerfRollbackFrameTimestamps.Reset();

    // FORK: re-seed per session so a run is reproducible from its config alone.
    PacketSimulationStream.Initialize(Config.PacketSimulationSeed);

    const FName RequestedSubsystem = Config.SocketSubsystemName.IsNone() ? PLATFORM_SOCKETSUBSYSTEM : Config.SocketSubsystemName;
    SocketSubsystem = ISocketSubsystem::Get(RequestedSubsystem);
    if (!SocketSubsystem)
    {
        OutError = FString::Printf(TEXT("Socket subsystem '%s' is not available."), *RequestedSubsystem.ToString());
        OnTransportError.Broadcast(OutError);
        return false;
    }

    Socket = SocketSubsystem->CreateSocket(NAME_DGram, TEXT("RollbackCore UDP Transport"), NAME_None);
    if (!Socket)
    {
        OutError = TEXT("Failed to create UDP socket.");
        OnTransportError.Broadcast(OutError);
        return false;
    }

    Socket->SetNonBlocking(true);
    Socket->SetReuseAddr(true);

    int32 NewBufferSize = 0;
    Socket->SetSendBufferSize(Config.SendBufferBytes, NewBufferSize);
    Socket->SetReceiveBufferSize(Config.ReceiveBufferBytes, NewBufferSize);

    TSharedRef<FInternetAddr> BindAddress = SocketSubsystem->CreateInternetAddr();
    BindAddress->SetAnyAddress();
    BindAddress->SetPort(Config.LocalPort);

    if (!Socket->Bind(*BindAddress))
    {
        OutError = FString::Printf(TEXT("Failed to bind UDP socket to port %d."), Config.LocalPort);
        OnTransportError.Broadcast(OutError);
        StopTransport();
        return false;
    }

    TSharedRef<FInternetAddr> BoundAddress = SocketSubsystem->CreateInternetAddr();
    Socket->GetAddress(*BoundAddress);
    Config.LocalPort = BoundAddress->GetPort();

    if (!Config.RemoteHost.IsEmpty() && Config.RemotePort > 0)
    {
        if (!ConnectToPeer(-1, Config.RemoteHost, Config.RemotePort, OutError))
        {
            return false;
        }
    }

    return true;
}

void URollbackNetSubsystem::StopTransport()
{
    // FORK: a handshake cannot outlive its socket; fail it with a reason instead of
    // leaving the manager frozen in WaitingForPeer until the timeout.
    if (bMatchHandshakeActive && MatchHandshakeState == ERollbackMatchState::WaitingForPeer)
    {
        FailMatchHandshake(TEXT("transport stopped before the match configuration was agreed"));
    }

    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected)
        {
            Peer.bConnected = false;
            OnPeerDisconnected.Broadcast(Peer.PlayerId, TEXT("Transport stopped."));
        }
    }
    Peers.Reset();

    if (Socket && SocketSubsystem)
    {
        Socket->Close();
        SocketSubsystem->DestroySocket(Socket);
    }

    Socket = nullptr;
    SocketSubsystem = nullptr;
    DelayedIncomingPackets.Reset();
    DelayedOutgoingPackets.Reset();
}

bool URollbackNetSubsystem::ConnectToPeer(int32 PlayerId, const FString& RemoteHost, int32 RemotePort, FString& OutError)
{
    if (!Socket || !SocketSubsystem)
    {
        OutError = TEXT("StartUdpPeer must succeed before connecting to a remote peer.");
        OnTransportError.Broadcast(OutError);
        return false;
    }

    if (Peers.Num() >= Config.MaxPeers)
    {
        OutError = FString::Printf(TEXT("Maximum peer count (%d) reached."), Config.MaxPeers);
        OnTransportError.Broadcast(OutError);
        return false;
    }

    if (PlayerId >= 0)
    {
        if (FRemotePeer* Existing = FindPeerByPlayerId(PlayerId))
        {
            OutError = FString::Printf(TEXT("Already connected to player %d."), PlayerId);
            return false;
        }
    }

    TSharedPtr<FInternetAddr> Endpoint;
    if (!ResolveEndpoint(RemoteHost, RemotePort, Endpoint, OutError))
    {
        OnTransportError.Broadcast(OutError);
        return false;
    }

    FRemotePeer NewPeer;
    NewPeer.PlayerId = PlayerId;
    NewPeer.Endpoint = Endpoint;
    NewPeer.bConnected = true;
    NewPeer.LastActivityTime = FPlatformTime::Seconds();
    NewPeer.LastHeartbeatSentTime = FPlatformTime::Seconds();
    Peers.Add(MoveTemp(NewPeer));

    Stats.ConnectedPeerCount = Peers.Num();

    FRemotePeer& Peer = Peers.Last();
    const FString EndpointStr = Peer.Endpoint->ToString(true);
    OnTransportConnected.Broadcast(EndpointStr);

    return SendHello(Peer);
}

void URollbackNetSubsystem::DisconnectPeer(int32 PlayerId)
{
    int32 Index = INDEX_NONE;
    for (int32 i = 0; i < Peers.Num(); ++i)
    {
        if (Peers[i].PlayerId == PlayerId)
        {
            Index = i;
            break;
        }
    }

    if (Index == INDEX_NONE)
    {
        return;
    }

    FRemotePeer Peer = MoveTemp(Peers[Index]);
    Peers.RemoveAtSwap(Index);
    Stats.ConnectedPeerCount = Peers.Num();

    OnPeerDisconnected.Broadcast(Peer.PlayerId, TEXT("Disconnected by local request."));
}

bool URollbackNetSubsystem::SendInputFrame(int32 PlayerId, int32 Frame, FRollbackInput Input, bool bReliable)
{
    if (!Socket || Peers.Num() == 0)
    {
        return false;
    }

    // FORK: quantize before the input is recorded or sent, so the history we resend
    // for redundancy is byte-identical to what the local simulation consumed.
    Input.Quantize();

    // FORK: history and pruning are per player. The redundant frames below are read
    // from the history of THIS player only, so a packet about player A never carries
    // player B's inputs.
    TMap<int32, FRollbackInput>& PlayerHistory = LocalInputHistory.FindOrAdd(PlayerId);
    PlayerHistory.Add(Frame, Input);
    // FORK: the history must hold at least MaxResendFrames (+ margin) frames, because
    // the resend below can reach back that far. 180 already covered the old maximum.
    const int32 MaxResend = FMath::Clamp(Config.MaxResendFrames, 1, 60);
    const int32 HistoryKeepFrames = FMath::Max3(Config.InputRedundancyFrames + 120, MaxResend + 120, 180);
    PlayerHistory.Remove(Frame - HistoryKeepFrames);

    // FORK: header (18) + ack-block count (1) + room for 8 ack pairs (8 x 8) stay free,
    // so a packet full of entries still fits MaxPacketBytes. Each entry is 18 bytes.
    const int32 EntryBudget = FMath::Max(1, (Config.MaxPacketBytes - 18 - 1 - 64) / 18);
    const int32 MaxEntries = FMath::Min(MaxResend, EntryBudget);

    bool bAllSent = true;
    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected && Peer.Endpoint.IsValid())
        {
            // FORK: the frame list is built PER PEER. Unreliable packets with a fixed
            // window of the last InputRedundancyFrames frames lose inputs forever when
            // more consecutive packets than that are lost (a normal Wi-Fi hiccup): the
            // receiver keeps its prediction for the hole and the two sims diverge
            // silently. Now each packet re-sends everything since the last frame this
            // peer confirmed contiguous (Peer.AckedLocalFrame, learned from the
            // input-ack block of its packets).
            int32 FirstFrame = Frame - MaxResend + 1;
            if (const int32* Acked = Peer.AckedLocalFrame.Find(PlayerId))
            {
                FirstFrame = *Acked + 1;
            }
            // The ack is always one round trip stale, so never send less than the old
            // redundancy window: the newest frames must still go out every packet.
            FirstFrame = FMath::Min(FirstFrame, Frame - Config.InputRedundancyFrames);
            // Never older than the history holds.
            FirstFrame = FMath::Max(FirstFrame, Frame - HistoryKeepFrames + 1);

            // If the hole is wider than the cap, send the OLDEST MaxEntries - 1 frames
            // from FirstFrame plus the current frame: filling the hole is what matters
            // (the receiver cannot advance past it), and the frames in between follow
            // in the next packets as the ack moves forward. The current frame always
            // goes out so the receiver's prediction never runs on stale input, even
            // when the round trip alone is longer than the cap (very high latency).
            const bool bCapped = (Frame - FirstFrame + 1) > MaxEntries;
            const int32 LastFrame = bCapped ? FirstFrame + MaxEntries - 2 : Frame;

            TArray<FNetworkInputFrame> Frames;
            for (int32 HistoryFrame = FirstFrame; HistoryFrame <= Frame; ++HistoryFrame)
            {
                if (HistoryFrame > LastFrame && HistoryFrame != Frame)
                {
                    continue;
                }
                if (const FRollbackInput* FoundInput = PlayerHistory.Find(HistoryFrame))
                {
                    FNetworkInputFrame FrameInput;
                    FrameInput.PlayerId = PlayerId;
                    FrameInput.Frame = HistoryFrame;
                    FrameInput.Input = *FoundInput;
                    Frames.Add(FrameInput);
                    if (HistoryFrame < Frame - Config.InputRedundancyFrames)
                    {
                        Stats.InputFramesResent++;
                    }
                }
            }

            if (!SendInputPacket(Peer, Frames, bReliable))
            {
                bAllSent = false;
            }
        }
    }

    return bAllSent;
}

bool URollbackNetSubsystem::ConsumeRemoteInput(int32 PlayerId, int32 Frame, FRollbackInput& OutInput) const
{
    if (const TMap<int32, FRollbackInput>* PlayerInputs = RemoteInputBuffer.Find(PlayerId))
    {
        if (const FRollbackInput* FoundInput = PlayerInputs->Find(Frame))
        {
            OutInput = *FoundInput;
            return true;
        }
    }

    OutInput = FRollbackInput();
    return false;
}

int32 URollbackNetSubsystem::GetContiguousRemoteFrame(int32 PlayerId) const
{
    const int32* Found = ContiguousRemoteFrame.Find(PlayerId);
    return Found ? *Found : INDEX_NONE;
}

void URollbackNetSubsystem::SimulateOutgoingBurstLoss(int32 PacketCount)
{
    BurstLossPacketsRemaining = FMath::Max(0, PacketCount);
}

void URollbackNetSubsystem::BufferRemoteInputForRollback(int32 PlayerId, int32 Frame, FRollbackInput Input)
{
    CacheRemoteInput(PlayerId, Frame, Input);
}

void URollbackNetSubsystem::ApplyBufferedInputsToState(URollbackStateComponent* StateComponent, int32 PlayerId, int32 FromFrame, int32 ToFrame, bool& bOutChanged, int32& OutEarliestChangedFrame)
{
    bOutChanged = false;
    OutEarliestChangedFrame = -1;

    if (!StateComponent)
    {
        return;
    }

    const TMap<int32, FRollbackInput>* PlayerInputs = RemoteInputBuffer.Find(PlayerId);
    if (!PlayerInputs)
    {
        return;
    }

    const int32 StartFrame = FMath::Min(FromFrame, ToFrame);
    const int32 EndFrame = FMath::Max(FromFrame, ToFrame);
    for (int32 Frame = StartFrame; Frame <= EndFrame; ++Frame)
    {
        if (const FRollbackInput* BufferedInput = PlayerInputs->Find(Frame))
        {
            if (StateComponent->GetInputForFrame(Frame) != *BufferedInput)
            {
                StateComponent->InjectInputForFrame(Frame, *BufferedInput);
                bOutChanged = true;
                if (OutEarliestChangedFrame < 0)
                {
                    OutEarliestChangedFrame = Frame;
                }
            }
        }
    }
}

bool URollbackNetSubsystem::IsConnectedToPeer() const
{
    for (const FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected)
        {
            return true;
        }
    }
    return false;
}

FRollbackTransportStats URollbackNetSubsystem::GetTransportStats() const
{
    FRollbackTransportStats CurrentStats = Stats;
    int32 TotalPending = 0;
    for (const FRemotePeer& Peer : Peers)
    {
        TotalPending += Peer.PendingReliable.Num();
    }
    CurrentStats.PendingReliablePackets = TotalPending;
    CurrentStats.ConnectedPeerCount = Peers.Num();
    return CurrentStats;
}

FString URollbackNetSubsystem::GetRemoteEndpointString() const
{
    for (const FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected && Peer.Endpoint.IsValid())
        {
            return Peer.Endpoint->ToString(true);
        }
    }
    return FString();
}

FString URollbackNetSubsystem::GetLocalEndpointString() const
{
    if (!Socket || !SocketSubsystem)
    {
        return FString();
    }

    TSharedRef<FInternetAddr> LocalAddress = SocketSubsystem->CreateInternetAddr();
    Socket->GetAddress(*LocalAddress);
    return LocalAddress->ToString(true);
}

TArray<int32> URollbackNetSubsystem::GetConnectedPeerIds() const
{
    TArray<int32> Ids;
    for (const FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected && Peer.PlayerId >= 0)
        {
            Ids.Add(Peer.PlayerId);
        }
    }
    return Ids;
}

TArray<FRollbackPeerInfo> URollbackNetSubsystem::GetAllPeerInfo() const
{
    TArray<FRollbackPeerInfo> Infos;
    const double Now = FPlatformTime::Seconds();
    for (const FRemotePeer& Peer : Peers)
    {
        FRollbackPeerInfo Info;
        Info.PlayerId = Peer.PlayerId;
        Info.EndpointString = Peer.Endpoint.IsValid() ? Peer.Endpoint->ToString(true) : FString();
        Info.bIsConnected = Peer.bConnected;
        Info.LastActivitySecondsAgo = Peer.bConnected ? static_cast<float>(Now - Peer.LastActivityTime) : 0.0f;
        Info.RoundTripMs = Peer.LastRoundTripMs;
        Info.PacketsSentToPeer = Peer.PacketsSentToPeer;
        Info.PacketsReceivedFromPeer = Peer.PacketsReceivedFromPeer;
        Infos.Add(MoveTemp(Info));
    }
    return Infos;
}

void URollbackNetSubsystem::FlushTransport()
{
    const double NowSeconds = FPlatformTime::Seconds();
    ReleaseDelayedOutgoing(NowSeconds);
    PumpSocket(NowSeconds);
    ReleaseDelayedIncoming(NowSeconds);
    ResendReliablePackets(NowSeconds);
    CheckPeerTimeouts(NowSeconds);
    SendHeartbeats(NowSeconds);
    UpdatePerformanceStats(NowSeconds);
    TickMatchHandshake();

    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.bAckDirty)
        {
            SendAck(Peer);
            Peer.bAckDirty = false;
        }
    }
}

bool URollbackNetSubsystem::TickFunction(float DeltaTime)
{
    FlushTransport();
    return true;
}

void URollbackNetSubsystem::PumpSocket(double NowSeconds)
{
    if (!Socket || !SocketSubsystem)
    {
        return;
    }

    static constexpr int32 MaxPacketsPerPump = 64;
    for (int32 PacketIndex = 0; PacketIndex < MaxPacketsPerPump; ++PacketIndex)
    {
        TArray<uint8> Payload;
        Payload.SetNumUninitialized(Config.MaxPacketBytes);

        int32 BytesRead = 0;
        TSharedRef<FInternetAddr> Sender = SocketSubsystem->CreateInternetAddr();
        if (!Socket->RecvFrom(Payload.GetData(), Payload.Num(), BytesRead, *Sender) || BytesRead <= 0)
        {
            break;
        }

        Payload.SetNum(BytesRead);
        Stats.PacketsReceived++;
        Stats.BytesReceived += BytesRead;
        PerfBytesReceivedLastWindow += BytesRead;

        // FORK: seeded stream, not the global RNG - the drop pattern has to repeat
        // for a netcode repro to mean anything.
        if (Config.bEnablePacketLossSimulation && PacketSimulationStream.FRandRange(0.0f, 100.0f) < Config.SimulatedIncomingPacketLossPercent)
        {
            Stats.PacketsDroppedBySimulation++;
            continue;
        }

        const int32 MaxLatencyMs = FMath::Max(Config.SimulatedMinLatencyMs, Config.SimulatedMaxLatencyMs);
        if (Config.bEnablePacketLossSimulation && MaxLatencyMs > 0)
        {
            const int32 DelayMs = PacketSimulationStream.RandRange(FMath::Min(Config.SimulatedMinLatencyMs, MaxLatencyMs), MaxLatencyMs);
            FDelayedPacket Delayed;
            Delayed.Payload = MoveTemp(Payload);
            Delayed.Endpoint = Sender->Clone();
            Delayed.ReleaseSeconds = NowSeconds + static_cast<double>(DelayMs) / 1000.0;
            DelayedIncomingPackets.Add(MoveTemp(Delayed));
            continue;
        }

        ProcessIncomingPayload(Payload, Sender, NowSeconds);
    }
}

void URollbackNetSubsystem::ProcessIncomingPayload(const TArray<uint8>& Payload, TSharedRef<FInternetAddr> Sender, double NowSeconds)
{
    FMemoryReader Reader(Payload);

    uint32 Magic = 0;
    uint8 Version = 0;
    uint8 PacketType = 0;
    uint32 Sequence = 0;
    uint32 AckSequence = 0;
    int32 InputCount = 0;

    Reader << Magic;
    Reader << Version;

    // FORK: a packet with OUR magic but another version is a peer running a different
    // build. It used to vanish silently, which looks like "the other player never
    // connects". Say so once per endpoint, and if a match handshake is waiting on that
    // very peer, fail it now with the reason instead of letting it time out.
    if (!Reader.IsError() && Magic == RollbackNet::PacketMagic && Version != RollbackNet::PacketVersion)
    {
        const FString SenderKey = Sender->ToString(true);
        bool bAlreadyWarned = false;
        VersionWarnedEndpoints.Add(SenderKey, &bAlreadyWarned);
        const FString VersionReason = FString::Printf(
            TEXT("peer %s speaks rollback packet version %d, this build speaks %d; update both games"),
            *SenderKey, static_cast<int32>(Version), static_cast<int32>(RollbackNet::PacketVersion));
        if (!bAlreadyWarned)
        {
            UE_LOG(LogRollbackCore, Warning, TEXT("RollbackNet: %s."), *VersionReason);
        }
        if (bMatchHandshakeActive && MatchHandshakeState == ERollbackMatchState::WaitingForPeer && FindPeerByEndpoint(*Sender))
        {
            FailMatchHandshake(VersionReason);
        }
        return;
    }

    Reader << PacketType;
    Reader << Sequence;
    Reader << AckSequence;
    Reader << InputCount;

    if (Reader.IsError() || Magic != RollbackNet::PacketMagic || Version != RollbackNet::PacketVersion || InputCount < 0 || InputCount > 64)
    {
        return;
    }

    // FORK: the whole packet (input entries, then the input-ack block) is parsed
    // BEFORE any state changes, for every packet type. The ack block used to not
    // exist, and Hello/Heartbeat/Ack returned early, so the ack block of those would
    // have been skipped; a malformed block now drops the packet like a malformed entry.
    // FORK: axes arrive as the quantized integers the sender simulated, so
    // the receiver reconstructs exactly the sender's value. The old format
    // carried floats that were widened back into a double FVector, so the
    // two peers simulated different numbers and every comparison against a
    // locally produced input reported a false mismatch.
    TArray<FNetworkInputFrame> ParsedInputs;
    ParsedInputs.Reserve(InputCount);
    for (int32 Index = 0; Index < InputCount; ++Index)
    {
        FNetworkInputFrame InputFrame;
        int16 AxisX = 0;
        int16 AxisY = 0;
        int16 AxisZ = 0;
        Reader << InputFrame.PlayerId;
        Reader << InputFrame.Frame;
        Reader << InputFrame.Input.Buttons;
        Reader << AxisX;
        Reader << AxisY;
        Reader << AxisZ;

        if (Reader.IsError())
        {
            return;
        }

        InputFrame.Input.SetQuantizedAxes(FIntVector(AxisX, AxisY, AxisZ));
        ParsedInputs.Add(InputFrame);
    }

    uint8 AckCount = 0;
    Reader << AckCount;
    if (Reader.IsError() || AckCount > 16)
    {
        return;
    }

    TArray<TPair<int32, int32>> InputAcks;
    InputAcks.Reserve(AckCount);
    for (int32 Index = 0; Index < AckCount; ++Index)
    {
        int32 AckPlayerId = 0;
        int32 AckFrame = 0;
        Reader << AckPlayerId;
        Reader << AckFrame;
        InputAcks.Emplace(AckPlayerId, AckFrame);
    }

    if (Reader.IsError())
    {
        return;
    }

    // FORK: StateFingerprint packets carry one more block after the ack block: a
    // uint8 count (at most 8) then count x (int32 frame, uint32 fingerprint). Parsed
    // here with everything else so a malformed one drops the packet before any state
    // changes.
    TArray<TPair<int32, uint32>> ParsedFingerprints;
    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::StateFingerprint))
    {
        uint8 FingerprintCount = 0;
        Reader << FingerprintCount;
        if (Reader.IsError() || FingerprintCount > 8)
        {
            return;
        }
        for (int32 Index = 0; Index < FingerprintCount; ++Index)
        {
            int32 FingerprintFrame = 0;
            uint32 Fingerprint = 0;
            Reader << FingerprintFrame;
            Reader << Fingerprint;
            ParsedFingerprints.Emplace(FingerprintFrame, Fingerprint);
        }
        if (Reader.IsError())
        {
            return;
        }
    }

    // FORK: MatchConfig packets carry one more block after the ack block (uint8 status,
    // nine int32 fields), parsed here before any state changes like the block above.
    uint8 ParsedMatchStatus = 0;
    FRollbackMatchConfig ParsedMatchConfig;
    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::MatchConfig))
    {
        Reader << ParsedMatchStatus;
        if (Reader.IsError() || ParsedMatchStatus > static_cast<uint8>(RollbackNet::EMatchStatus::Reject))
        {
            return;
        }
        RollbackNet::SerializeMatchConfig(Reader, ParsedMatchConfig);
        if (Reader.IsError())
        {
            return;
        }
    }

    FRemotePeer* Peer = FindPeerByEndpoint(*Sender);

    if (!Peer && Config.bAcceptFirstRemotePeer && Peers.Num() < Config.MaxPeers)
    {
        FRemotePeer NewPeer;
        NewPeer.PlayerId = -1;
        NewPeer.Endpoint = Sender->Clone();
        NewPeer.bConnected = true;
        NewPeer.LastActivityTime = NowSeconds;
        NewPeer.LastHeartbeatSentTime = NowSeconds;
        Peers.Add(MoveTemp(NewPeer));
        Peer = &Peers.Last();
        Stats.ConnectedPeerCount = Peers.Num();
        OnTransportConnected.Broadcast(Sender->ToString(true));
    }

    if (!Peer)
    {
        return;
    }

    Peer->LastActivityTime = NowSeconds;
    Peer->PacketsReceivedFromPeer++;
    Stats.LastReceivedSequence = Sequence;

    RemoveAckedPackets(*Peer, AckSequence, NowSeconds);
    MarkSequenceReceived(*Peer, Sequence);

    // FORK: apply the input-ack block of EVERY packet type. Only ids this machine
    // really sends for are kept (a peer cannot grow our map with arbitrary ids), and
    // the value only moves forward: an old packet arriving late must not rewind it.
    for (const TPair<int32, int32>& InputAck : InputAcks)
    {
        if (!LocalInputHistory.Contains(InputAck.Key))
        {
            continue;
        }

        int32* Acked = Peer->AckedLocalFrame.Find(InputAck.Key);
        if (!Acked)
        {
            Peer->AckedLocalFrame.Add(InputAck.Key, InputAck.Value);
        }
        else if (InputAck.Value > *Acked)
        {
            *Acked = InputAck.Value;
        }
    }

    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::Hello))
    {
        Peer->bAckDirty = true;
        return;
    }

    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::Heartbeat))
    {
        Peer->bAckDirty = true;
        return;
    }

    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::Ack))
    {
        return;
    }

    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::MatchConfig))
    {
        // Reliable packet: acknowledge it like a Hello, whatever we do with it.
        Peer->bAckDirty = true;

        // Always keep the newest config this peer sent: a config that arrives BEFORE
        // our BeginMatchHandshake is evaluated when Begin is called.
        Peer->MatchConfig = ParsedMatchConfig;
        Peer->bHasMatchConfig = true;

        if (!bMatchHandshakeActive || MatchHandshakeState != ERollbackMatchState::WaitingForPeer)
        {
            return;
        }

        if (ParsedMatchStatus == static_cast<uint8>(RollbackNet::EMatchStatus::Reject))
        {
            // The reject carries the peer's own config, so we can say WHY from here too.
            const FString Why = FRollbackMatchConfig::DescribeMismatch(LocalMatchConfig, Peer->MatchConfig);
            FailMatchHandshake(FString::Printf(TEXT("peer %s rejected our match configuration: %s"),
                *Sender->ToString(true), Why.IsEmpty() ? TEXT("(it did not say why)") : *Why));
            return;
        }

        // Accept is honoured only while WE are waiting: it answers our proposal, so a
        // late duplicate of an old handshake's Accept can never complete a new one.
        if (ParsedMatchStatus == static_cast<uint8>(RollbackNet::EMatchStatus::Accept))
        {
            Peer->bMatchPeerAccepted = true;
        }

        // Evaluate: mismatch -> Reject + fail; match -> we send our Accept (once per
        // handshake and peer, which is what keeps this from ping-ponging); everybody
        // accepted both ways -> agreed.
        EvaluateMatchHandshake();
        return;
    }

    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::StateFingerprint))
    {
        for (const TPair<int32, uint32>& Fingerprint : ParsedFingerprints)
        {
            PendingRemoteFingerprints.Add(Fingerprint);
        }
        // The manager consumes these every frame; the cap only matters if it stops.
        while (PendingRemoteFingerprints.Num() > 64)
        {
            PendingRemoteFingerprints.RemoveAt(0);
        }
        return;
    }

    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::Input))
    {
        bool bRejectedForeignPlayer = false;
        // FORK: lowest frame accepted per player in THIS packet, to seed the
        // contiguous-frame base the first time a player is seen.
        TMap<int32, int32> LowestAcceptedFrame;
        for (const FNetworkInputFrame& InputFrame : ParsedInputs)
        {
            // FORK: the entry is fully read first (the stream has to advance), then
            // dropped if this peer has no right to that player id.
            if (!ClaimRemotePlayerForPeer(*Peer, InputFrame.PlayerId))
            {
                bRejectedForeignPlayer = true;
                continue;
            }

            if (Peer->PlayerId < 0 && InputFrame.PlayerId >= 0)
            {
                Peer->PlayerId = InputFrame.PlayerId;
            }

            CacheRemoteInput(InputFrame.PlayerId, InputFrame.Frame, InputFrame.Input);

            int32& Lowest = LowestAcceptedFrame.FindOrAdd(InputFrame.PlayerId, InputFrame.Frame);
            Lowest = FMath::Min(Lowest, InputFrame.Frame);
        }

        for (const TPair<int32, int32>& Accepted : LowestAcceptedFrame)
        {
            AdvanceContiguousRemoteFrame(Accepted.Key, Accepted.Value);
        }

        if (bRejectedForeignPlayer)
        {
            Stats.RejectedForeignPlayerPackets++;
            // Rate limited: the first rejection, then one line per 120 (about 2 s of
            // a 60 Hz stream), so a misbehaving peer cannot flood the log.
            if (Stats.RejectedForeignPlayerPackets == 1 || Stats.RejectedForeignPlayerPackets % 120 == 0)
            {
                UE_LOG(LogRollbackCore, Warning, TEXT("RollbackNet: rejected input packet from %s carrying a player id it does not own (%d rejected so far)."),
                    *Sender->ToString(true), Stats.RejectedForeignPlayerPackets);
            }
        }

        Peer->bAckDirty = true;
    }
}

void URollbackNetSubsystem::ReleaseDelayedIncoming(double NowSeconds)
{
    for (int32 Index = DelayedIncomingPackets.Num() - 1; Index >= 0; --Index)
    {
        if (DelayedIncomingPackets[Index].ReleaseSeconds <= NowSeconds && DelayedIncomingPackets[Index].Endpoint.IsValid())
        {
            FDelayedPacket Delayed = MoveTemp(DelayedIncomingPackets[Index]);
            DelayedIncomingPackets.RemoveAtSwap(Index);
            ProcessIncomingPayload(Delayed.Payload, Delayed.Endpoint.ToSharedRef(), NowSeconds);
        }
    }
}

void URollbackNetSubsystem::ReleaseDelayedOutgoing(double NowSeconds)
{
    for (int32 Index = DelayedOutgoingPackets.Num() - 1; Index >= 0; --Index)
    {
        if (DelayedOutgoingPackets[Index].ReleaseSeconds <= NowSeconds && DelayedOutgoingPackets[Index].Endpoint.IsValid())
        {
            FDelayedPacket Delayed = MoveTemp(DelayedOutgoingPackets[Index]);
            DelayedOutgoingPackets.RemoveAtSwap(Index);
            SendRawPacketNow(Delayed.Payload, *Delayed.Endpoint);
        }
    }
}

void URollbackNetSubsystem::ResendReliablePackets(double NowSeconds)
{
    if (!Socket)
    {
        return;
    }

    for (FRemotePeer& Peer : Peers)
    {
        TArray<uint32> ExceededSequences;

        for (TPair<uint32, FPendingReliablePacket>& Pending : Peer.PendingReliable)
        {
            FPendingReliablePacket& Packet = Pending.Value;
            if (Packet.Destination.IsValid() && NowSeconds - Packet.LastSentSeconds >= Config.ResendAfterSeconds)
            {
                if (Packet.SendAttempts >= Config.MaxReliableRetryCount)
                {
                    ExceededSequences.Add(Pending.Key);
                    continue;
                }

                SendRawPacket(Packet.Payload, Packet.Destination.ToSharedRef(), true);
                Packet.LastSentSeconds = NowSeconds;
                Packet.SendAttempts++;
                Stats.PacketsResent++;
                Peer.PacketsSentToPeer++;
            }
        }

        for (uint32 Seq : ExceededSequences)
        {
            Peer.PendingReliable.Remove(Seq);
            OnPeerMaxRetriesExceeded.Broadcast(Peer.PlayerId, static_cast<int32>(Seq));
        }
    }
}

void URollbackNetSubsystem::CheckPeerTimeouts(double NowSeconds)
{
    for (int32 i = Peers.Num() - 1; i >= 0; --i)
    {
        FRemotePeer& Peer = Peers[i];
        if (Peer.bConnected && (NowSeconds - Peer.LastActivityTime) >= static_cast<double>(Config.PeerTimeoutSeconds))
        {
            const int32 DisconnectedPlayerId = Peer.PlayerId;
            OnPeerDisconnected.Broadcast(DisconnectedPlayerId, TEXT("Peer timed out (no activity)."));
            Peers.RemoveAtSwap(i);
            Stats.ConnectedPeerCount = Peers.Num();
        }
    }
}

void URollbackNetSubsystem::SendHeartbeats(double NowSeconds)
{
    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected && (NowSeconds - Peer.LastHeartbeatSentTime) >= static_cast<double>(Config.HeartbeatIntervalSeconds))
        {
            SendHeartbeat(Peer);
            Peer.LastHeartbeatSentTime = NowSeconds;
        }
    }
}

bool URollbackNetSubsystem::SendHello(FRemotePeer& Peer)
{
    static const TArray<FNetworkInputFrame> EmptyInputs;
    return SendPacket(Peer, static_cast<uint8>(RollbackNet::EWirePacketType::Hello), EmptyInputs, true);
}

bool URollbackNetSubsystem::SendHeartbeat(FRemotePeer& Peer)
{
    static const TArray<FNetworkInputFrame> EmptyInputs;
    return SendPacket(Peer, static_cast<uint8>(RollbackNet::EWirePacketType::Heartbeat), EmptyInputs, false);
}

bool URollbackNetSubsystem::SendAck(FRemotePeer& Peer)
{
    static const TArray<FNetworkInputFrame> EmptyInputs;
    return SendPacket(Peer, static_cast<uint8>(RollbackNet::EWirePacketType::Ack), EmptyInputs, false);
}

bool URollbackNetSubsystem::SendInputPacket(FRemotePeer& Peer, const TArray<FNetworkInputFrame>& InputFrames, bool bReliable)
{
    return SendPacket(Peer, static_cast<uint8>(RollbackNet::EWirePacketType::Input), InputFrames, bReliable);
}

void URollbackNetSubsystem::SendStateFingerprint(int32 Frame, uint32 Fingerprint)
{
    // FORK: unreliable on purpose. Each packet repeats the last 4 fingerprints, so a
    // single loss is covered by the next one and a long loss just means that frame
    // is never compared - which is harmless, unlike a retransmit queue for a check.
    bool bKnown = false;
    for (const TPair<int32, uint32>& Recent : RecentLocalFingerprints)
    {
        bKnown |= (Recent.Key == Frame);
    }
    if (!bKnown)
    {
        RecentLocalFingerprints.Emplace(Frame, Fingerprint);
        while (RecentLocalFingerprints.Num() > 4)
        {
            RecentLocalFingerprints.RemoveAt(0);
        }
    }

    const TArray<FNetworkInputFrame> NoInputs;
    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected)
        {
            SendPacket(Peer, static_cast<uint8>(RollbackNet::EWirePacketType::StateFingerprint), NoInputs, false, &RecentLocalFingerprints);
        }
    }
}

// ---------------------------------------------------------------------------------
// FORK: match-start handshake. Today each machine starts counting frames when its
// world opens, with no agreement on "frame 0 is now", on a seed, or on the settings
// that change the simulation. A mismatch there (tick rate, rollback depth, input
// delay, a different roster) only shows up much later as a desync nobody can explain.
// This exchanges one reliable config packet per peer, refuses incompatible configs
// with a readable reason, and combines the two free values symmetrically: no host
// role, both machines compute the same start frame and seed from the same proposals.
// ---------------------------------------------------------------------------------

bool URollbackNetSubsystem::BeginMatchHandshake(const FRollbackMatchConfig& Local, FString& OutError)
{
    if (!Socket || !SocketSubsystem)
    {
        OutError = TEXT("StartUdpPeer must succeed before a match handshake can begin.");
        return false;
    }

    if (!IsConnectedToPeer())
    {
        OutError = TEXT("A match handshake needs at least one connected peer (call ConnectToPeer first).");
        return false;
    }

    LocalMatchConfig = Local;
    AgreedMatchConfig = FRollbackMatchConfig();
    MatchHandshakeState = ERollbackMatchState::WaitingForPeer;
    bMatchHandshakeActive = true;
    bMatchAgreed = false;
    MatchFailReason.Reset();
    MatchHandshakeStartSeconds = FPlatformTime::Seconds();

    const URollbackCoreSettings* Settings = GetDefault<URollbackCoreSettings>();
    MatchHandshakeTimeoutSeconds = Settings ? FMath::Max(0.1f, Settings->MatchHandshakeTimeoutSeconds) : 10.0f;

    // Per-handshake flags start clean; the configs peers already sent are KEPT, they
    // are evaluated right below (the two machines may call Begin in any order).
    for (FRemotePeer& Peer : Peers)
    {
        Peer.bSentMatchProposal = false;
        Peer.bSentMatchAccept = false;
        Peer.bSentMatchReject = false;
        Peer.bMatchPeerAccepted = false;
    }

    EvaluateMatchHandshake();
    return true;
}

void URollbackNetSubsystem::CancelMatchHandshake()
{
    if (bMatchHandshakeActive && MatchHandshakeState == ERollbackMatchState::WaitingForPeer)
    {
        FailMatchHandshake(TEXT("match handshake cancelled"));
        return;
    }

    MatchHandshakeState = ERollbackMatchState::Running;
    bMatchHandshakeActive = false;
    bMatchAgreed = false;
    MatchFailReason.Reset();
    AgreedMatchConfig = FRollbackMatchConfig();
    ResetPeerMatchState();
}

void URollbackNetSubsystem::TickMatchHandshake()
{
    if (!bMatchHandshakeActive || MatchHandshakeState != ERollbackMatchState::WaitingForPeer)
    {
        return;
    }

    if (FPlatformTime::Seconds() - MatchHandshakeStartSeconds >= static_cast<double>(MatchHandshakeTimeoutSeconds))
    {
        FailMatchHandshake(TEXT("timed out waiting for the peer's match config"));
        return;
    }

    // Also covers a peer that connected after Begin: it still is owed our proposal.
    EvaluateMatchHandshake();
}

bool URollbackNetSubsystem::SendMatchConfig(FRemotePeer& Peer, uint8 MatchStatus)
{
    static const TArray<FNetworkInputFrame> EmptyInputs;
    // Reliable: a lost proposal would otherwise stall the whole match until the timeout.
    return SendPacket(Peer, static_cast<uint8>(RollbackNet::EWirePacketType::MatchConfig), EmptyInputs, true, nullptr, &LocalMatchConfig, MatchStatus);
}

void URollbackNetSubsystem::EvaluateMatchHandshake()
{
    if (!bMatchHandshakeActive || MatchHandshakeState != ERollbackMatchState::WaitingForPeer)
    {
        return;
    }

    bool bAnyPeer = false;
    bool bEveryoneAgreed = true;
    for (FRemotePeer& Peer : Peers)
    {
        if (!Peer.bConnected)
        {
            continue;
        }
        bAnyPeer = true;

        if (!Peer.bSentMatchProposal)
        {
            Peer.bSentMatchProposal = true;
            SendMatchConfig(Peer, static_cast<uint8>(RollbackNet::EMatchStatus::Proposal));
        }

        if (!Peer.bHasMatchConfig)
        {
            bEveryoneAgreed = false;
            continue;
        }

        const FString Mismatch = FRollbackMatchConfig::DescribeMismatch(LocalMatchConfig, Peer.MatchConfig);
        if (!Mismatch.IsEmpty())
        {
            // Tell the peer once (it normally detects the same thing from our proposal,
            // but a Reject carries the explanation across even if it has not yet).
            if (!Peer.bSentMatchReject)
            {
                Peer.bSentMatchReject = true;
                SendMatchConfig(Peer, static_cast<uint8>(RollbackNet::EMatchStatus::Reject));
            }
            const FString PeerName = Peer.Endpoint.IsValid() ? Peer.Endpoint->ToString(true) : FString(TEXT("?"));
            FailMatchHandshake(FString::Printf(TEXT("match configuration mismatch with peer %s: %s"), *PeerName, *Mismatch));
            return;
        }

        // The peer's config is compatible: accept it, once per handshake and peer.
        // Sending our Accept only when WE have not yet is the "no ping-pong" rule.
        if (!Peer.bSentMatchAccept)
        {
            Peer.bSentMatchAccept = true;
            SendMatchConfig(Peer, static_cast<uint8>(RollbackNet::EMatchStatus::Accept));
        }

        if (!Peer.bMatchPeerAccepted)
        {
            bEveryoneAgreed = false;
        }
    }

    if (!bAnyPeer || !bEveryoneAgreed)
    {
        return;
    }

    // Agreed. Start frame: the highest proposal, so nobody has to rewind below its own
    // past. Seed: every proposal sorted ascending and folded, the same on every
    // machine and picked by none of them alone.
    int32 StartFrame = LocalMatchConfig.StartFrame;
    TArray<uint32> Seeds;
    Seeds.Add(static_cast<uint32>(LocalMatchConfig.SeedProposal));
    for (const FRemotePeer& Peer : Peers)
    {
        if (Peer.bConnected && Peer.bHasMatchConfig)
        {
            StartFrame = FMath::Max(StartFrame, Peer.MatchConfig.StartFrame);
            Seeds.Add(static_cast<uint32>(Peer.MatchConfig.SeedProposal));
        }
    }
    Seeds.Sort();
    uint32 FoldedSeed = Seeds[0];
    for (int32 Index = 1; Index < Seeds.Num(); ++Index)
    {
        FoldedSeed = HashCombineFast(FoldedSeed, Seeds[Index]);
    }

    AgreedMatchConfig = LocalMatchConfig;
    AgreedMatchConfig.AgreedStartFrame = StartFrame;
    AgreedMatchConfig.AgreedSeed = static_cast<int32>(FoldedSeed);
    bMatchAgreed = true;
    bMatchHandshakeActive = false;
    MatchHandshakeState = ERollbackMatchState::Running;
    MatchFailReason.Reset();
    UE_LOG(LogRollbackCore, Display, TEXT("Match configuration agreed with %d peer(s): start frame %d, seed %d."),
        Seeds.Num() - 1, AgreedMatchConfig.AgreedStartFrame, AgreedMatchConfig.AgreedSeed);
    ResetPeerMatchState();
}

void URollbackNetSubsystem::FailMatchHandshake(const FString& Reason)
{
    MatchHandshakeState = ERollbackMatchState::Failed;
    bMatchHandshakeActive = false;
    bMatchAgreed = false;
    MatchFailReason = Reason;
    UE_LOG(LogRollbackCore, Warning, TEXT("Match handshake failed: %s"), *Reason);
    ResetPeerMatchState();
}

void URollbackNetSubsystem::ResetPeerMatchState()
{
    // The handshake is over (agreed, failed or cancelled): forget the per-peer config
    // and flags, so the next handshake can never evaluate a stale peer config.
    for (FRemotePeer& Peer : Peers)
    {
        Peer.bHasMatchConfig = false;
        Peer.MatchConfig = FRollbackMatchConfig();
        Peer.bSentMatchProposal = false;
        Peer.bSentMatchAccept = false;
        Peer.bSentMatchReject = false;
        Peer.bMatchPeerAccepted = false;
    }
}


void URollbackNetSubsystem::ConsumeRemoteStateFingerprints(TArray<TPair<int32, uint32>>& Out)
{
    Out.Append(PendingRemoteFingerprints);
    PendingRemoteFingerprints.Reset();
}

bool URollbackNetSubsystem::SendPacket(FRemotePeer& Peer, uint8 PacketType, const TArray<FNetworkInputFrame>& InputFrames, bool bReliable, const TArray<TPair<int32, uint32>>* Fingerprints, const FRollbackMatchConfig* MatchConfig, uint8 MatchStatus)
{
    if (!Peer.Endpoint.IsValid())
    {
        return false;
    }

    TArray<uint8> Payload;
    FMemoryWriter Writer(Payload);

    uint32 Magic = RollbackNet::PacketMagic;
    uint8 Version = RollbackNet::PacketVersion;
    uint32 Sequence = Peer.NextOutgoingSequence++;
    uint32 AckSequence = Peer.HighestContiguousReceivedSequence;
    int32 InputCount = InputFrames.Num();

    Writer << Magic;
    Writer << Version;
    Writer << PacketType;
    Writer << Sequence;
    Writer << AckSequence;
    Writer << InputCount;

    for (const FNetworkInputFrame& InputFrame : InputFrames)
    {
        int32 PId = InputFrame.PlayerId;
        int32 Frame = InputFrame.Frame;
        int32 Buttons = InputFrame.Input.Buttons;

        // FORK: send the quantized integer, not a narrowed float. See
        // ProcessIncomingPayload and FRollbackInput for why the float round trip was
        // a correctness bug and not just a precision one.
        const FIntVector QuantizedAxes = InputFrame.Input.GetQuantizedAxes();
        int16 AxisX = static_cast<int16>(QuantizedAxes.X);
        int16 AxisY = static_cast<int16>(QuantizedAxes.Y);
        int16 AxisZ = static_cast<int16>(QuantizedAxes.Z);

        Writer << PId;
        Writer << Frame;
        Writer << Buttons;
        Writer << AxisX;
        Writer << AxisY;
        Writer << AxisZ;
    }

    // FORK: input-ack block, on every packet type: for each remote player THIS
    // destination peer owns, the highest frame we hold with no gap before it. The
    // peer uses it to re-send everything after it (see SendInputFrame). Capped at 16
    // pairs, which is what the reader accepts.
    TArray<TPair<int32, int32>> InputAcks;
    {
        const FString PeerKey = Peer.Endpoint->ToString(true);
        for (const TPair<int32, FString>& Owner : RemotePlayerOwners)
        {
            if (Owner.Value == PeerKey && InputAcks.Num() < 16)
            {
                if (const int32* Contiguous = ContiguousRemoteFrame.Find(Owner.Key))
                {
                    InputAcks.Emplace(Owner.Key, *Contiguous);
                }
            }
        }
    }
    uint8 AckCount = static_cast<uint8>(InputAcks.Num());
    Writer << AckCount;
    for (TPair<int32, int32>& InputAck : InputAcks)
    {
        Writer << InputAck.Key;
        Writer << InputAck.Value;
    }

    // FORK: fingerprint block, only for StateFingerprint packets (see the reader).
    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::StateFingerprint))
    {
        uint8 FingerprintCount = Fingerprints ? static_cast<uint8>(FMath::Min(Fingerprints->Num(), 8)) : 0;
        Writer << FingerprintCount;
        for (int32 Index = 0; Index < FingerprintCount; ++Index)
        {
            int32 FingerprintFrame = (*Fingerprints)[Index].Key;
            uint32 Fingerprint = (*Fingerprints)[Index].Value;
            Writer << FingerprintFrame;
            Writer << Fingerprint;
        }
    }

    // FORK: match-config block, only for MatchConfig packets (see the reader).
    if (PacketType == static_cast<uint8>(RollbackNet::EWirePacketType::MatchConfig))
    {
        uint8 StatusToWrite = MatchStatus;
        FRollbackMatchConfig ConfigToWrite = MatchConfig ? *MatchConfig : FRollbackMatchConfig();
        Writer << StatusToWrite;
        RollbackNet::SerializeMatchConfig(Writer, ConfigToWrite);
    }

    if (Payload.Num() > Config.MaxPacketBytes)
    {
        const FString Error = FString::Printf(TEXT("Rollback packet is %d bytes, above MaxPacketBytes=%d."), Payload.Num(), Config.MaxPacketBytes);
        OnTransportError.Broadcast(Error);
        return false;
    }

    const double NowSeconds = FPlatformTime::Seconds();
    if (bReliable)
    {
        FPendingReliablePacket PendingPacket;
        PendingPacket.Payload = Payload;
        PendingPacket.Destination = Peer.Endpoint->Clone();
        PendingPacket.LastSentSeconds = NowSeconds;
        PendingPacket.SendAttempts = 1;
        Peer.PendingReliable.Add(Sequence, MoveTemp(PendingPacket));
    }

    Stats.LastSentSequence = Sequence;
    Peer.PacketsSentToPeer++;
    return SendRawPacket(Payload, Peer.Endpoint.ToSharedRef(), true);
}

bool URollbackNetSubsystem::SendRawPacket(const TArray<uint8>& Payload, TSharedRef<FInternetAddr> Destination, bool bApplySimulation)
{
    if (!Socket)
    {
        return false;
    }

    // FORK: explicit burst loss (SimulateOutgoingBurstLoss). Checked before the seeded
    // random drop and independent of bEnablePacketLossSimulation: the caller asked for
    // it by name. Counts as a simulated drop like the random ones.
    if (bApplySimulation && BurstLossPacketsRemaining > 0)
    {
        --BurstLossPacketsRemaining;
        Stats.PacketsDroppedBySimulation++;
        return true;
    }

    // FORK: seeded stream - see PumpSocket.
    if (bApplySimulation && Config.bEnablePacketLossSimulation && PacketSimulationStream.FRandRange(0.0f, 100.0f) < Config.SimulatedOutgoingPacketLossPercent)
    {
        Stats.PacketsDroppedBySimulation++;
        return true;
    }

    const int32 MaxLatencyMs = FMath::Max(Config.SimulatedMinLatencyMs, Config.SimulatedMaxLatencyMs);
    if (bApplySimulation && Config.bEnablePacketLossSimulation && MaxLatencyMs > 0)
    {
        const int32 DelayMs = PacketSimulationStream.RandRange(FMath::Min(Config.SimulatedMinLatencyMs, MaxLatencyMs), MaxLatencyMs);
        FDelayedPacket Delayed;
        Delayed.Payload = Payload;
        Delayed.Endpoint = Destination->Clone();
        Delayed.ReleaseSeconds = FPlatformTime::Seconds() + static_cast<double>(DelayMs) / 1000.0;
        DelayedOutgoingPackets.Add(MoveTemp(Delayed));
        return true;
    }

    return SendRawPacketNow(Payload, *Destination);
}

bool URollbackNetSubsystem::SendRawPacketNow(const TArray<uint8>& Payload, const FInternetAddr& Destination)
{
    int32 BytesSent = 0;
    const bool bSent = Socket && Socket->SendTo(Payload.GetData(), Payload.Num(), BytesSent, Destination);
    if (bSent)
    {
        Stats.PacketsSent++;
        Stats.BytesSent += BytesSent;
        PerfBytesSentLastWindow += BytesSent;
    }
    return bSent && BytesSent == Payload.Num();
}

void URollbackNetSubsystem::MarkSequenceReceived(FRemotePeer& Peer, uint32 Sequence)
{
    if (Sequence == 0)
    {
        return;
    }

    Peer.ReceivedSequences.Add(Sequence);
    while (Peer.ReceivedSequences.Contains(Peer.HighestContiguousReceivedSequence + 1))
    {
        Peer.HighestContiguousReceivedSequence++;
        Peer.ReceivedSequences.Remove(Peer.HighestContiguousReceivedSequence - 512);
    }
}

void URollbackNetSubsystem::RemoveAckedPackets(FRemotePeer& Peer, uint32 AckSequence, double NowSeconds)
{
    TArray<uint32> AckedSequences;
    for (const TPair<uint32, FPendingReliablePacket>& Pending : Peer.PendingReliable)
    {
        if (Pending.Key <= AckSequence)
        {
            AckedSequences.Add(Pending.Key);
            Peer.LastRoundTripMs = static_cast<float>((NowSeconds - Pending.Value.LastSentSeconds) * 1000.0);
        }
    }

    for (uint32 AckedSequence : AckedSequences)
    {
        Peer.PendingReliable.Remove(AckedSequence);
    }

    if (AckSequence > static_cast<uint32>(Stats.LastAckedSequence))
    {
        Stats.LastAckedSequence = AckSequence;
    }

    float MaxRtt = 0.0f;
    for (const FRemotePeer& P : Peers)
    {
        MaxRtt = FMath::Max(MaxRtt, P.LastRoundTripMs);
    }
    Stats.LastRoundTripMs = MaxRtt;
}

void URollbackNetSubsystem::CacheRemoteInput(int32 PlayerId, int32 Frame, const FRollbackInput& InInput)
{
    // FORK: single quantization point for everything entering the remote buffer.
    // Wire values are already on the grid, so this only matters for inputs pushed in
    // by hand through BufferRemoteInputForRollback - which must not be able to store
    // a value the wire could never have carried.
    FRollbackInput Input = InInput;
    Input.Quantize();

    TMap<int32, FRollbackInput>& PlayerInputs = RemoteInputBuffer.FindOrAdd(PlayerId);
    const FRollbackInput* ExistingInput = PlayerInputs.Find(Frame);
    if (!ExistingInput || *ExistingInput != Input)
    {
        PlayerInputs.Add(Frame, Input);
        Stats.LastReceivedFrame = FMath::Max(Stats.LastReceivedFrame, Frame);
        OnRemoteInputReceived.Broadcast(PlayerId, Frame, Input);
    }

    PlayerInputs.Remove(Frame - 600);
}

// FORK: contiguous-frame tracking for a REMOTE player. The first time a player is seen
// the base is (lowest frame of that first accepted packet) - 1: we cannot ask for
// frames from before the sender's own history, so the first packet defines the start.
// From then on it advances while the buffer holds Contiguous + 1. A hole stops it, and
// the sender (which is told this number) re-sends from the hole on.
void URollbackNetSubsystem::AdvanceContiguousRemoteFrame(int32 PlayerId, int32 LowestFrameInPacket)
{
    const TMap<int32, FRollbackInput>* PlayerInputs = RemoteInputBuffer.Find(PlayerId);
    if (!PlayerInputs)
    {
        return;
    }

    int32& Contiguous = ContiguousRemoteFrame.FindOrAdd(PlayerId, LowestFrameInPacket - 1);
    while (PlayerInputs->Contains(Contiguous + 1))
    {
        ++Contiguous;
    }
}

// FORK: there is no explicit player-id assignment on the wire to check against: the
// PlayerId a peer was connected with is only a label (in practice it is not even the
// id its packets carry, and one peer may host several local players). So the rule is
// the minimal safe one:
//  1. a player id this machine has sent for (a key of LocalInputHistory) is ours, and
//     no peer may send it back to us;
//  2. the first peer to send a player id owns it; the same id from any OTHER peer is
//     rejected for as long as the owner is still in the peer list (if the owner left,
//     the id is free again, e.g. a reconnect from a new port).
bool URollbackNetSubsystem::ClaimRemotePlayerForPeer(const FRemotePeer& Peer, int32 PlayerId)
{
    if (LocalInputHistory.Contains(PlayerId) || !Peer.Endpoint.IsValid())
    {
        return false;
    }

    const FString PeerKey = Peer.Endpoint->ToString(true);
    if (const FString* Owner = RemotePlayerOwners.Find(PlayerId))
    {
        if (*Owner == PeerKey)
        {
            return true;
        }

        for (const FRemotePeer& Other : Peers)
        {
            if (Other.Endpoint.IsValid() && Other.Endpoint->ToString(true) == *Owner)
            {
                return false;
            }
        }
    }

    RemotePlayerOwners.Add(PlayerId, PeerKey);
    return true;
}

URollbackNetSubsystem::FRemotePeer* URollbackNetSubsystem::FindPeerByEndpoint(const FInternetAddr& Addr)
{
    const FString AddrStr = Addr.ToString(true);
    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.Endpoint.IsValid() && Peer.Endpoint->ToString(true) == AddrStr)
        {
            return &Peer;
        }
    }
    return nullptr;
}

URollbackNetSubsystem::FRemotePeer* URollbackNetSubsystem::FindPeerByPlayerId(int32 PlayerId)
{
    for (FRemotePeer& Peer : Peers)
    {
        if (Peer.PlayerId == PlayerId)
        {
            return &Peer;
        }
    }
    return nullptr;
}

bool URollbackNetSubsystem::ResolveEndpoint(const FString& Host, int32 Port, TSharedPtr<FInternetAddr>& OutEndpoint, FString& OutError) const
{
    if (!SocketSubsystem)
    {
        OutError = TEXT("Socket subsystem is not initialized.");
        return false;
    }

    if (Host.IsEmpty() || Port <= 0 || Port > 65535)
    {
        OutError = FString::Printf(TEXT("Invalid endpoint '%s:%d'."), *Host, Port);
        return false;
    }

    OutEndpoint = SocketSubsystem->GetAddressFromString(Host);
    if (!OutEndpoint.IsValid())
    {
        FAddressInfoResult AddressInfo = SocketSubsystem->GetAddressInfo(*Host, nullptr, EAddressInfoFlags::Default, NAME_None, ESocketType::SOCKTYPE_Datagram);
        if (AddressInfo.Results.Num() > 0)
        {
            OutEndpoint = AddressInfo.Results[0].Address->Clone();
        }
    }

    if (!OutEndpoint.IsValid())
    {
        OutError = FString::Printf(TEXT("Could not resolve host '%s'."), *Host);
        return false;
    }

    OutEndpoint->SetPort(Port);
    return true;
}

void URollbackNetSubsystem::UpdatePerformanceStats(double NowSeconds)
{
    const double Elapsed = NowSeconds - PerfLastBandwidthTime;
    if (Elapsed >= 1.0)
    {
        PerfStats.BytesSentPerSecond = static_cast<float>(PerfBytesSentLastWindow) / static_cast<float>(Elapsed);
        PerfStats.BytesReceivedPerSecond = static_cast<float>(PerfBytesReceivedLastWindow) / static_cast<float>(Elapsed);
        PerfBytesSentLastWindow = 0;
        PerfBytesReceivedLastWindow = 0;
        PerfLastBandwidthTime = NowSeconds;
    }

    if (PerfSimulationTimes.Num() > 0)
    {
        float Sum = 0.0f;
        float Max = 0.0f;
        for (float V : PerfSimulationTimes)
        {
            Sum += V;
            if (V > Max) Max = V;
        }
        PerfStats.AvgSimulationTimeMs = Sum / static_cast<float>(PerfSimulationTimes.Num());
        PerfStats.MaxSimulationTimeMs = Max;
    }

    if (PerfRollbackTimes.Num() > 0)
    {
        float Sum = 0.0f;
        float Max = 0.0f;
        for (float V : PerfRollbackTimes)
        {
            Sum += V;
            if (V > Max) Max = V;
        }
        PerfStats.AvgRollbackTimeMs = Sum / static_cast<float>(PerfRollbackTimes.Num());
        PerfStats.MaxRollbackTimeMs = Max;
    }

    if (PerfSerializeTimes.Num() > 0)
    {
        float Sum = 0.0f;
        float Max = 0.0f;
        for (float V : PerfSerializeTimes)
        {
            Sum += V;
            if (V > Max) Max = V;
        }
        PerfStats.AvgStateSerializeTimeMs = Sum / static_cast<float>(PerfSerializeTimes.Num());
        PerfStats.MaxStateSerializeTimeMs = Max;
    }

    if (PerfStateSizes.Num() > 0)
    {
        float Sum = 0.0f;
        for (float V : PerfStateSizes) Sum += V;
        PerfStats.AvgStateSnapshotBytes = Sum / static_cast<float>(PerfStateSizes.Num());
    }

    const int32 CurrentSecond = static_cast<int32>(NowSeconds);
    int32 CountThisSecond = 0;
    for (int32 Ts : PerfRollbackFrameTimestamps)
    {
        if (Ts >= CurrentSecond) CountThisSecond++;
    }
    PerfStats.RollbacksInLastSecond = CountThisSecond;

    PerfStats.ConnectedPeerCount = Peers.Num();
    // FORK: removed "PerfStats.DesyncCount = PerfStats.DesyncCount;". DesyncCount is
    // owned by RecordDesync(); the self-assignment did nothing but suggest otherwise.
}

void URollbackNetSubsystem::RecordSimulationTime(float Ms)
{
    PerfSimulationTimes.Add(Ms);
    if (PerfSimulationTimes.Num() > PerfHistorySize) PerfSimulationTimes.RemoveAt(0);
    PerfStats.FramesSimulated++;
}

void URollbackNetSubsystem::RecordRollbackTime(float Ms, int32 DepthFrames)
{
    PerfRollbackTimes.Add(Ms);
    if (PerfRollbackTimes.Num() > PerfHistorySize) PerfRollbackTimes.RemoveAt(0);
    PerfRollbackFrameTimestamps.Add(static_cast<int32>(FPlatformTime::Seconds()));
    if (PerfRollbackFrameTimestamps.Num() > 120) PerfRollbackFrameTimestamps.RemoveAt(0);
    PerfStats.MaxRollbackDepthFrames = FMath::Max(PerfStats.MaxRollbackDepthFrames, DepthFrames);
    PerfStats.TotalRollbackCount++;
    PerfStats.FramesWithRollback++;
}

void URollbackNetSubsystem::RecordSerializeTime(float Ms, int32 StateBytes)
{
    PerfSerializeTimes.Add(Ms);
    if (PerfSerializeTimes.Num() > PerfHistorySize) PerfSerializeTimes.RemoveAt(0);
    PerfStateSizes.Add(StateBytes);
    if (PerfStateSizes.Num() > PerfHistorySize) PerfStateSizes.RemoveAt(0);
}

void URollbackNetSubsystem::RecordDesync()
{
    PerfStats.DesyncCount++;
}

void URollbackNetSubsystem::SetEntityCount(int32 Count)
{
    PerfStats.RegisteredEntityCount = Count;
}
