// JN Softworks fork - not upstream RollbackCore.
// FORK: test-only entity and desync listener for the rollback cancel tests.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "RollbackEntity.h"
#include "RollbackTestEntity.generated.h"

/**
 * FORK: the smallest possible rollback entity: one integer that grows by one per
 * simulated frame. Its whole history is one integer per frame, so a test can tell
 * exactly which frames were simulated, loaded and re-simulated.
 *
 * Lets a test make the entity refuse to load (FailLoadsBelowFrame) without a
 * world, an actor or a component - the manager only sees IRollbackEntity.
 */
UCLASS()
class URollbackTestEntity : public UObject, public IRollbackEntity
{
    GENERATED_BODY()

public:
    int32 EntityId = INDEX_NONE;

    /** The simulated state. */
    int32 Value = 0;

    /** LoadRollbackState(Frame) returns false for every Frame below this. INDEX_NONE = never refuses. */
    int32 FailLoadsBelowFrame = INDEX_NONE;

    int32 TickCount = 0;
    int32 ReplayTickCount = 0;

    /** Every frame LoadRollbackState was asked for, in order, refused ones included. */
    TArray<int32> LoadedFrames;

    TMap<int32, int32> History;

    virtual void RollbackTick(float DeltaTime, int32 Frame, bool bIsReplay) override
    {
        ++Value;
        ++TickCount;
        if (bIsReplay)
        {
            ++ReplayTickCount;
        }
    }

    virtual void SaveRollbackState(int32 Frame) override
    {
        History.Add(Frame, Value);
    }

    virtual bool LoadRollbackState(int32 Frame) override
    {
        LoadedFrames.Add(Frame);
        if (FailLoadsBelowFrame != INDEX_NONE && Frame < FailLoadsBelowFrame)
        {
            return false;
        }

        if (const int32* Saved = History.Find(Frame))
        {
            Value = *Saved;
            return true;
        }
        return false;
    }

    virtual int32 GetRollbackEntityId() const override { return EntityId; }

    /** What IsRollbackInputConfirmed answers; a test flips it to hold the fingerprint back. */
    bool bInputConfirmed = true;

    virtual bool GetRollbackStateFingerprint(int32 Frame, uint32& OutFingerprint) const override
    {
        const int32* Saved = History.Find(Frame);
        if (!Saved)
        {
            return false;
        }
        OutFingerprint = static_cast<uint32>(*Saved) * 2654435761u + 17u;
        return true;
    }

    virtual bool IsRollbackInputConfirmed(int32 Frame) const override { return bInputConfirmed; }
};

/** FORK: records OnDesyncDetected, which is a dynamic delegate and so needs a UFUNCTION. */
UCLASS()
class URollbackTestDesyncListener : public UObject
{
    GENERATED_BODY()

public:
    int32 EventCount = 0;
    int32 LastFrame = -1;
    FString LastEntityName;

    UFUNCTION()
    void OnDesync(int32 Frame, const FString& EntityName, int32 ChecksumMismatch)
    {
        ++EventCount;
        LastFrame = Frame;
        LastEntityName = EntityName;
    }
};

/** FORK: records OnMatchStarted / OnMatchStartFailed of the match-start handshake. */
UCLASS()
class URollbackTestMatchListener : public UObject
{
    GENERATED_BODY()

public:
    int32 StartedCount = 0;
    int32 StartedFrame = -1;
    int32 StartedSeed = 0;
    int32 FailedCount = 0;
    FString LastFailReason;

    UFUNCTION()
    void OnStarted(int32 StartFrame, int32 Seed)
    {
        ++StartedCount;
        StartedFrame = StartFrame;
        StartedSeed = Seed;
    }

    UFUNCTION()
    void OnFailed(const FString& Reason)
    {
        ++FailedCount;
        LastFailReason = Reason;
    }
};
