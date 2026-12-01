#pragma once

#include <mutex>
#include <unordered_set>

namespace migoto {

// A Present consumes signals before running callbacks. A callback can signal the
// same preset again and that signal belongs to its next update.
class PresetTriggerState {
public:
	unsigned unique_triggers_required = 0;

	void Trigger(const void *command)
	{
		std::lock_guard<std::mutex> lock(mutex);
		if (unique_triggers_required) {
			distinct.insert(command);
			triggered |= distinct.size() >= unique_triggers_required;
		} else {
			triggered = true;
		}
	}

	void Exclude()
	{
		std::lock_guard<std::mutex> lock(mutex);
		excluded = true;
	}

	bool Consume()
	{
		std::lock_guard<std::mutex> lock(mutex);
		const bool requested = triggered && !excluded;
		distinct.clear();
		triggered = excluded = false;
		return requested;
	}

private:
	std::mutex mutex;
	std::unordered_set<const void *> distinct;
	bool triggered = false, excluded = false;
};

} // namespace migoto
