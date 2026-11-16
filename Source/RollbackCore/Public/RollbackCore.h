// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).
// Determinism fixes live behind "FORK:" comments; do not assume upstream parity.

#pragma once
#include "Logging/LogMacros.h"
#include "Modules/ModuleManager.h"

// FORK: the plugin had no log category of its own, so the determinism diagnostics
// added by this fork had nowhere to go that could be filtered or silenced.
ROLLBACKCORE_API DECLARE_LOG_CATEGORY_EXTERN(LogRollbackCore, Log, All);

class FRollbackCoreModule : public IModuleInterface
{
public:
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
};