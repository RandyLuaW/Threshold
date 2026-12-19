#pragma once

#include <cstdint>
#include <string_view>

namespace Portal::VerticalDoor
{
	// Only called for a teleporting DOOR. Inspect the winning base records,
	// including the unloaded end. A cell name or a pitch alone is ambiguous.
	struct End
	{
		std::uint32_t base{};
		std::string_view model{};
		int x{}, y{}, z{};  // OBND extents in the model's own axes

		[[nodiscard]] bool Vertical() const noexcept
		{
			if (!base || model.empty()) return false;
			auto name = model.substr(model.find_last_of("/\\") + 1);
			char buffer[128]{};
			if (name.size() > sizeof(buffer)) return false;
			for (std::size_t i = 0; i < name.size(); ++i) {
				const auto c = name[i];
				buffer[i] = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
			}
			name = { buffer, name.size() };
			if (!name.ends_with(".nif")) return false;

			// Model replacements can keep a vanilla ID, and clones often keep
			// the vanilla mesh. Match the mesh even when OBND is missing.
			for (const auto known : { "farmbtrapdoor01.nif", "farmbtrapdoor02.nif",
			         "shiptrapdoor01.nif", "shipkatariahtrapdoor01.nif", "winterholdtrapdoor01.nif",
			         "shipkatariahtrapdoorladder01.nif", "shipkatariahtrapdoorladder02.nif",
			         "shipanchorchain01.nif", "shipkatariahanchorwoodhole01.nif", "impwell01.nif",
			         "riftenrwhallladderdoor01.nif", "riftenrwroomladder01.nif",
			         "trapdoorladder01.nif", "trapdoorladder02.nif", "riftenrwhallsewerhole01.nif",
			         "impsewerhole01.nif", "smddoorholecei01.nif", "dwefacadeliftleverloadup01.nif",
			         "dwefacadeliftleverloaddown01.nif" }) {
				if (name == known) return true;
			}
			if (x <= 0 || y <= 0 || z <= 0) return false;
			const bool flat = 2*z < x && 2*z < y;
			const bool tall = z >= 160 && z >= 2*x && z >= 2*y;
			const bool lid = z <= 144 && (2*x < y || 2*y < x);
			const bool ladder = name.contains("ladder");
			const bool hatch = name.contains("trapdoor") || name.contains("trap_door") ||
			                   name.contains("hatch") || name.contains("manhole") || name.contains("ceilingdoor");
			return (ladder && tall) || (hatch && (flat || lid || tall));
		}
	};

	[[nodiscard]] inline bool Skip(bool enabled, End source, End linked) noexcept
	{
		return enabled && (source.Vertical() || linked.Vertical());
	}
}
