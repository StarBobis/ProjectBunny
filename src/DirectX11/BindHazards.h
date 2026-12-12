#pragma once

#include <map>
#include <optional>
#include <string>

class CommandListCommand;
class CustomResource;

struct BindConflict {
    std::wstring resource;
    std::wstring input_slot;
    std::wstring output_slot;
};

// Tracks static resource references within one straight-line INI phase.
class BindHazardTracker {
public:
    std::optional<BindConflict> Observe(CommandListCommand& command);
    void Reset() { bindings.clear(); }

private:
    struct Binding {
        const CustomResource* resource;
        bool output;
    };
    std::map<std::wstring, Binding> bindings;
};
