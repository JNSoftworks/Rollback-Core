// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// This component is kept only to run the bundled demo. See the warning below.

#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "RollbackMovementComponent.generated.h"

/**
 * DEMO MOVER - NOT SUITABLE FOR ROLLBACK SIMULATION.
 *
 * FORK: the class name and its original comments claimed determinism it does not
 * have. It exists to make the bundled demo map move; nothing else should use it.
 */
UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent))
class ROLLBACKCORE_API URollbackMovementComponent : public UActorComponent
{
	GENERATED_BODY()

public:
	URollbackMovementComponent();

    /**
     * Moves the owner by InputVector * MoveSpeed * DeltaTime. DEMO ONLY.
     *
     * NOT DETERMINISTIC, and therefore not safe to call from a rollback tick:
     *  - the move is applied with AddActorWorldOffset(..., bSweep=true), which resolves
     *    through Chaos scene queries. Their result depends on the physics scene's
     *    current contents, broadphase ordering and solver state - none of which are
     *    reproduced when a frame is replayed, let alone on another machine. Replaying
     *    the same input can therefore produce a different position.
     *  - rounding InputVector to 1/1000 (kept below) narrows the input, which is not
     *    the same thing as making the resulting motion reproducible.
     *
     * Drive rollback entities from your own fixed-point / integer mover with its own
     * collision resolution instead.
     */
    UFUNCTION(BlueprintCallable, Category = "Rollback|Movement")
    void DeterministicMove(FVector InputVector, float DeltaTime);

    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Rollback|Movement")
    float MoveSpeed = 500.0f;
};