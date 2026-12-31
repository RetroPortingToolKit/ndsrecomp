// nds_cost_policy.h - what the shared ARM core's code generator charges for each
// instruction of a DS program.
#pragma once

#include "arm_recomp/cost_policy.hpp"

const arm_recomp::CostPolicy& nds_cost_policy();
