// license:BSD-3-Clause
#pragma once

#include "smf.h"

namespace ui {

// One song on the player thread. Keep only the bytes needed to undo the
// override, including for songs loaded from memory without a path.
class player_drums
{
public:
	explicit player_drums(std::vector<smf::event> &events) : m_events(events) {}

	// True if the current song changed and its setup needs to be chased again.
	bool set(bool on)
	{
		if (on == m_on)
			return false;
		m_on = on;
		if (!on) {
			for (const auto &bank : m_saved)
				m_events[bank.index].bytes[2] = bank.msb;
			const bool changed = !m_saved.empty();
			m_saved.clear();
			return changed;
		}
		for (size_t i = 0; i < m_events.size(); ++i) {
			auto &e = m_events[i];
			auto &b = e.bytes;
			// Source port A only, before any DIN port folding. Leave CC32 alone.
			if (e.port == 0 && b.size() == 3 && b[0] == 0xb9 && b[1] == 0 && b[2] < 64) {
				m_saved.push_back({ i, b[2] });
				b[2] = 127;
			}
		}
		return !m_saved.empty();
	}

private:
	struct bank { size_t index; u8 msb; };
	std::vector<smf::event> &m_events;
	std::vector<bank> m_saved;
	bool m_on = false;
};

} // namespace ui
