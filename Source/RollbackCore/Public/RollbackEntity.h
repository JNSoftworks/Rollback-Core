// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// The IRollbackEntity signature differs from upstream; see the "FORK:" notes below.

#pragma once

#include "CoreMinimal.h"
#include "UObject/Interface.h"
#include "RollbackEntity.generated.h"

UINTERFACE(MinimalAPI)
class URollbackEntity : public UInterface
{
	GENERATED_BODY()
};

class ROLLBACKCORE_API IRollbackEntity
{
	GENERATED_BODY()

public:
    /**
     * FORK: bIsReplay makes the distinction between the two kinds of tick explicit.
     * false = this frame is happening for the first time; true = this frame already
     * happened and is being re-simulated after a correction. Replaying history must
     * never read anything that only exists in the present - live controller state
     * above all - or the replay produces a different past than the one it is
     * correcting. See URollbackStateComponent::RollbackTick.
     */
    virtual void RollbackTick(float DeltaTime, int32 Frame, bool bIsReplay) = 0;

    /**
     * FORK: the frame convention. The manager calls SaveRollbackState(Frame) BEFORE
     * RollbackTick(Frame), for every entity, so the snapshot stored under Frame is
     * the state Frame's input is applied to - the end of Frame - 1, not the end of
     * Frame. LoadRollbackState(Frame) must restore exactly that, and the manager
     * then replays Frame itself.
     *
     * Upstream saved after the tick but still replayed from the loaded frame, so
     * every rollback stepped one frame twice. An entity that keeps its own history
     * must store and look up by the same rule, or it reintroduces that bug for
     * itself alone.
     *
     * FORK: LoadRollbackState returns whether the state was restored EXACTLY for
     * Frame. Return false when the entity cannot do that - the snapshot for Frame
     * is gone (older than its ring or buffer), was never saved, or is stale - and
     * leave the entity untouched when you do. Restoring "something close" is the
     * worst answer: the manager would replay on top of it and the peers would
     * silently diverge. On false the manager cancels the whole rollback, puts every
     * other entity back to the present and reports a desync; see
     * URollbackManager::RollbackToFrame. A stateless entity returns true.
     *
     * The manager also calls LoadRollbackState(CurrentFrame) to undo a cancelled
     * rollback. The snapshot it asks for was saved moments earlier through
     * SaveRollbackState(CurrentFrame), so an entity must be able to restore the
     * frame it was JUST asked to save, and to land in the state it had before.
     */
	virtual void SaveRollbackState(int32 Frame) = 0;
	virtual bool LoadRollbackState(int32 Frame) = 0;

    /**
     * FORK: stable identity used to order entities inside a frame.
     *
     * URollbackManager used to tick and save entities in registration order, which is
     * BeginPlay/spawn order. Nothing guarantees two peers spawn actors in the same
     * order, and the moment one entity reads another's state (collision, grabs,
     * priority) the two machines diverge. Return something derived from the match
     * setup - player index, slot number - not from spawn order or object name.
     *
     * INDEX_NONE means "unassigned"; the manager sorts those last and logs that the
     * order is not guaranteed to match other peers.
     */
    virtual int32 GetRollbackEntityId() const { return INDEX_NONE; }
};