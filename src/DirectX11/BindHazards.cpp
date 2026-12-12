#include "BindHazards.h"

#include <typeinfo>

#include "CommandList.h"

namespace {

struct Slot {
    std::wstring name;
    bool output;
};

std::optional<Slot> PipelineSlot(const ResourceCopyTarget& target)
{
    if (target.evaluation_mode != ResourceCopyTargetEvaluationMode::RESOURCE)
        return std::nullopt;
    const std::wstring stage(1, target.shader_type);
    const auto index = std::to_wstring(target.slot);
    switch (target.type) {
    case ResourceCopyTargetType::SHADER_RESOURCE: return Slot{stage + L"s-t" + index, false};
    case ResourceCopyTargetType::CONSTANT_BUFFER: return Slot{stage + L"s-cb" + index, false};
    case ResourceCopyTargetType::VERTEX_BUFFER: return Slot{L"vb" + index, false};
    case ResourceCopyTargetType::INDEX_BUFFER: return Slot{L"ib", false};
    case ResourceCopyTargetType::RENDER_TARGET: return Slot{L"o" + index, true};
    case ResourceCopyTargetType::DEPTH_STENCIL_TARGET: return Slot{L"od", true};
    case ResourceCopyTargetType::UNORDERED_ACCESS_VIEW: return Slot{stage + L"s-u" + index, true};
    case ResourceCopyTargetType::STREAM_OUTPUT: return Slot{L"so" + index, true};
    default: return std::nullopt;
    }
}

CustomResource* StaticResource(ResourceCopyTarget& target)
{
    if (target.type == ResourceCopyTargetType::CUSTOM_RESOURCE &&
        target.evaluation_mode == ResourceCopyTargetEvaluationMode::RESOURCE && !target.pool_dynamic_index_expression)
        return target.GetCustomResource(nullptr);
    return nullptr;
}

} // namespace

std::optional<BindConflict> BindHazardTracker::Observe(CommandListCommand& command)
{
    // Scalar assignment changes neither slot identity nor a static resource.
    if (typeid(command) == typeid(VariableAssignment) || typeid(command) == typeid(ParamOverride))
        return std::nullopt;
    if (typeid(command) != typeid(ResourceCopyOperation)) {
        Reset(); // Includes control flow, callbacks, slot ranges, restores, and pool mutations.
        return std::nullopt;
    }
    auto& copy = static_cast<ResourceCopyOperation&>(command);
    if (copy.src.pool_dynamic_index_expression || copy.dst.pool_dynamic_index_expression || copy.dst.slot_expression ||
        (copy.options & ResourceCopyOptions::UNLESS_NULL) || copy.dst.type == ResourceCopyTargetType::THIS_RESOURCE) {
        Reset();
        return std::nullopt;
    }
    if (const auto* assigned = StaticResource(copy.dst)) {
        for (auto it = bindings.begin(); it != bindings.end();) {
            if (it->second.resource == assigned)
                it = bindings.erase(it);
            else
                ++it;
        }
        return std::nullopt;
    }
    const auto slot = PipelineSlot(copy.dst);
    if (!slot)
        return std::nullopt;
    bindings.erase(slot->name);
    const bool by_reference = (copy.options & ResourceCopyOptions::REFERENCE) &&
        !(copy.options & ResourceCopyOptions::COPY_MASK);
    const auto* resource = by_reference ? StaticResource(copy.src) : nullptr;
    if (!resource)
        return std::nullopt;

    std::optional<BindConflict> conflict;
    for (auto it = bindings.begin(); it != bindings.end();) {
        if (resource != it->second.resource || slot->output == it->second.output) {
            ++it;
            continue;
        }
        if (!conflict) {
            conflict = BindConflict{resource->name, slot->output ? it->first : slot->name,
                slot->output ? slot->name : it->first};
        }
        // D3D11 gives an overlapping output precedence over inputs.
        if (!slot->output)
            return conflict;
        it = bindings.erase(it);
    }
    bindings.emplace(slot->name, Binding{resource, slot->output});
    return conflict;
}
