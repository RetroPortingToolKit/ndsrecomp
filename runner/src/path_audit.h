#pragma once
struct NdsFrontendOptions;
struct NdsFrontendLiveStats;
void nds_path_audit_configure(const NdsFrontendOptions&);
// Preserve the last completed observation segment before state import resets
// the GPU/event histories. This is host diagnostics, never simulation state.
void nds_path_audit_before_restore();
void nds_path_audit_frontend_closed(const NdsFrontendLiveStats&);
void nds_path_audit_report();
