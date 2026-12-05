#pragma once
#include "build_policy.h"
#if defined(NDS_LEAN_DIAGNOSTICS) || !NDS_DIAGNOSTIC_RINGS
inline constexpr bool kNdsLeanDiagnostics = true;
#else
inline constexpr bool kNdsLeanDiagnostics = false;
#endif
