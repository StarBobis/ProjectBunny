#pragma once

#include "DX12Platform.h"

// Pipeline, descriptor, binding, and frame-analysis data models.
// Umbrella header: the models were split into per-responsibility headers
// under Core/Models. Include order matches the original declaration order.
//
//   Models/DX12PsoModels.h            - PSO / root signature / descriptor summaries
//   Models/DX12BindingModels.h        - resource summaries, frame/current binding
//                                       state, binding events
//   Models/DX12BindingTrackerModels.h - binding tracker shards/TLS caches, IA
//                                       regions, binding table exports

class DX12SimulateContext;

#include "Models/DX12PsoModels.h"
#include "Models/DX12BindingModels.h"
#include "Models/DX12BindingTrackerModels.h"
