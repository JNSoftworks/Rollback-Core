// Copyright (c) 2026 GregOrigin. All Rights Reserved.
//
// JN Softworks fork - not upstream RollbackCore.
// Fork changes Copyright (c) 2026 JN Softworks (MIT, see LICENSE).

#include "RollbackCore.h"

DEFINE_LOG_CATEGORY(LogRollbackCore);

#define LOCTEXT_NAMESPACE "FRollbackCoreModule"

void FRollbackCoreModule::StartupModule()
{
}

void FRollbackCoreModule::ShutdownModule()
{
}

#undef LOCTEXT_NAMESPACE
	
IMPLEMENT_MODULE(FRollbackCoreModule, RollbackCore)