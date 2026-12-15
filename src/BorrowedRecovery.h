#pragma once

#include "ColdStatics.h"

namespace Portal::BorrowedRecovery
{
	using ID = std::uint32_t;
	enum class Kind : std::uint8_t { None, Activator, Movable, Furniture, Container, Flora, Door };
	inline constexpr std::array labels{ "none", "ACTI", "MSTT", "FURN", "CONT", "FLOR", "DOOR" };

	// The address is an equality token only. Never dereference it after a cut.
	struct Model
	{
		ID world{}, cell{}, ref{}, base{};
		Kind kind{};
		ColdStatics::Grid grid{};
		float x{}, y{}, z{};
		std::uintptr_t root{};
		bool operator==(const Model&) const = default;

		[[nodiscard]] bool Valid() const noexcept
		{
			return world && cell && ref && base && kind != Kind::None && root && std::isfinite(z) &&
				ColdStatics::Coordinates(x, y) == grid;
		}

		[[nodiscard]] bool Matches(const Model& current, bool activeCell, bool parented) const noexcept
		{
			return activeCell && !parented && Valid() && *this == current;
		}
	};

	struct Pending
	{
		ID serial{}, world{}, center{};
		std::vector<Model> rows;

		bool Begin(ID batch, ID space, ID landing, ColdStatics::Cut cut, bool enabled, std::size_t limit) noexcept
		{
			*this = {};
			if (!enabled || !batch || !space || !landing || !cut.CanCollect() || !limit) return false;
			try { rows.reserve(limit); } catch (...) { return false; }
			serial = batch;
			world = space;
			center = landing;
			return true;
		}

		// Only the borrowed branch calls this immediately after its own DetachChild.
		void Confirm(const Model& before, bool detached, std::uintptr_t current) noexcept
		{
			if (!serial || !detached || before.world != world || !before.Valid() || before.root != current ||
			    rows.size() >= rows.capacity()) return;
			// RecordBorrowedPersistent already deduplicates the input by reference.
			rows.push_back(before);
		}

		[[nodiscard]] std::vector<Model> Take(ID space, ID landing, bool enabled) noexcept
		{
			auto out = std::exchange(rows, {});
			if (!enabled || !serial || space != world || landing != center) out.clear();
			serial = world = center = 0;
			return out;
		}
	};
}
