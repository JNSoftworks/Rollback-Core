// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Demo-only mover; the determinism claims were removed rather than the class.

#include "RollbackMovementComponent.h"
#include "GameFramework/Actor.h"
#include "RollbackCore.h"

URollbackMovementComponent::URollbackMovementComponent()
{
	PrimaryComponentTick.bCanEverTick = false;
}

void URollbackMovementComponent::DeterministicMove(FVector InputVector, float DeltaTime)
{
    AActor* Owner = GetOwner();
    if (!Owner) return;

    // FORK: say it once, loudly, rather than let the name imply a guarantee the
    // implementation cannot make. See the header for what is actually wrong here.
    static bool bWarnedNonDeterministic = false;
    if (!bWarnedNonDeterministic)
    {
        bWarnedNonDeterministic = true;
        UE_LOG(LogRollbackCore, Warning,
            TEXT("URollbackMovementComponent::DeterministicMove is a demo helper and is NOT deterministic: it moves via a swept AddActorWorldOffset, which resolves through Chaos scene queries that do not reproduce across replays or machines. Do not drive rollback entities with it."));
    }

    // Truncate to avoid floating point drift, simulating fixed-point math.
    // FORK: this narrows the input only. It does nothing about the sweep below,
    // which is where the actual non-determinism lives.
    InputVector.X = FMath::RoundToFloat(InputVector.X * 1000.f) / 1000.f;
    InputVector.Y = FMath::RoundToFloat(InputVector.Y * 1000.f) / 1000.f;
    InputVector.Z = FMath::RoundToFloat(InputVector.Z * 1000.f) / 1000.f;

    // FORK: use the caller's DeltaTime. The old code multiplied by a hardcoded
    // 0.016666f regardless of the step it was actually ticked for, so the distance
    // travelled silently disagreed with the frame that asked for it the moment the
    // simulation ran at anything other than 60Hz.
    FVector DeltaMove = InputVector * MoveSpeed * DeltaTime;
    Owner->AddActorWorldOffset(DeltaMove, true); // true = sweep for collision (see header)
}
