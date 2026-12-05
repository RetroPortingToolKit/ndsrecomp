#pragma once
struct NdsFrontendOptions;
struct NdsFrontendLiveStats;
void nds_path_audit_configure(const NdsFrontendOptions&);
void nds_path_audit_frontend_closed(const NdsFrontendLiveStats&);
void nds_path_audit_report();
