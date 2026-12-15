#pragma once

#include <array>
#include <cmath>
#include <string_view>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace Portal::ColdStatics
{
	using ID = std::uint32_t;

	struct Grid
	{
		std::int16_t x{}, y{};
		bool operator==(const Grid&) const = default;

		[[nodiscard]] bool Matches(std::int32_t cellX, std::int32_t cellY) const noexcept
		{
			return x == cellX && y == cellY;
		}
	};

	// A warm preview can also fail the saved-grid check (e.g. handover disabled).
	// Only a cold preview that actually crosses without handover may collect IDs.
	struct Cut
	{
		bool coldPreview{}, ready{}, crossing{}, saveGridMatches{};

		[[nodiscard]] bool CanCollect() const noexcept
		{
			return coldPreview && ready && crossing && !saveGridMatches;
		}
	};

	inline std::optional<Grid> Coordinates(float x, float y) noexcept
	{
		const auto gx = std::floor(x / 4096.0f);
		const auto gy = std::floor(y / 4096.0f);
		if (!(gx >= -32768 && gx <= 32767 && gy >= -32768 && gy <= 32767)) return {};
		return Grid{ static_cast<std::int16_t>(gx), static_cast<std::int16_t>(gy) };
	}

	// Used only for an unqueued, non-marker persistent ref. Never infer that
	// a water activator is script-free from the presence or absence of 3D.
	struct WaterPreview
	{
		bool enabled{}, cold{}, detached{}, linked{}, loaded{};
		[[nodiscard]] bool MayDefer() const noexcept
		{
			return enabled && cold && detached && !linked && !loaded;
		}
	};

	// Restrict the r11 exception to scenery water meshes. Normalize separators
	// and ASCII case locally, without changing the model path on the form.
	[[nodiscard]] inline bool WaterSurfaceModel(std::string_view path) noexcept
	{
		std::array<char, 512> normalized{};
		if (path.empty() || path.size() > normalized.size()) return false;
		for (std::size_t i = 0; i < path.size(); ++i) {
			const auto c = path[i];
			normalized[i] = c == '\\' ? '/' : c >= 'A' && c <= 'Z' ? static_cast<char>(c + 'a' - 'A') : c;
		}
		path = { normalized.data(), path.size() };
		if (path.starts_with("meshes/")) path.remove_prefix(7);
		if (!(path.starts_with("architecture/") || path.starts_with("landscape/")) ||
		    !path.ends_with(".nif") || path.find("..") != std::string_view::npos || path.find("trough") != std::string_view::npos) return false;
		const auto leaf = path.substr(path.rfind('/') + 1);
		return leaf.find("water") != std::string_view::npos || leaf.find("stream") != std::string_view::npos || leaf.find("pool") != std::string_view::npos || leaf.find("river") != std::string_view::npos;
	}

	enum class Kind : std::uint8_t { Static, Tree, WaterActivator, None };

	struct Options
	{
		bool statics{}, trees{}, waterActivators{};

		[[nodiscard]] bool Any() const noexcept { return statics || trees || waterActivators; }
		[[nodiscard]] bool Allows(Kind kind) const noexcept
		{
			return (kind == Kind::Static && statics) || (kind == Kind::Tree && trees) ||
			       (kind == Kind::WaterActivator && waterActivators);
		}
	};

	enum class Scripts : std::uint8_t { Unknown, Present, Clear };

	struct Identity
	{
		Kind kind{ Kind::None };
		ID cell{}, water{};

		bool operator==(const Identity&) const = default;

		// STAT retains the original coordinate check. New groups also need the same
		// attached owner cell. Water requires a positive check at BOTH observations.
		// The game adapter cannot prove that both the reference and its base are
		// script-free. An observation with no such proof must never admit ACTI.
		[[nodiscard]] bool Eligible(Options options, ID target, Scripts scripts = Scripts::Unknown) const noexcept
		{
			if (!options.Allows(kind)) return false;
			if (kind == Kind::Static) return true;
			if (!cell || cell != target) return false;
			return kind == Kind::Tree || (water && scripts == Scripts::Clear);
		}
	};

	struct Candidate
	{
		ID ref{}, base{};
		Grid location{};
		Identity source{ Kind::Static };
		ID sweepBatch{};
		bool operator==(const Candidate&) const = default;

		[[nodiscard]] bool MatchesSweep(Candidate current, ID batch, bool enabled) const noexcept
		{
			if (!enabled || !batch || sweepBatch != batch || current.sweepBatch ||
			    source.kind != Kind::WaterActivator || !source.cell || !source.water) return false;
			current.sweepBatch = batch;
			return *this == current;
		}

		[[nodiscard]] bool Matches(ID currentBase, std::optional<Grid> currentLocation,
		                           bool eligible, bool has3D, bool parented) const noexcept
		{
			return ref && base && currentBase == base && location == currentLocation &&
			       eligible && has3D && !parented;
		}
	};

	// The r11 route is independent of the borrowed ACTI script policy. Only
	// a recorded deferral followed by this preview's actual sweep may issue it.
	struct DeferredWater
	{
		static constexpr std::size_t kLimit = 64;
		ID batch{}, world{}, center{};
		std::array<Candidate, kLimit> rows{};
		std::size_t count{};

		[[nodiscard]] bool Matches(ID serial, ID space, ID dest) const noexcept
		{
			return batch && world && center && batch == serial && world == space && center == dest;
		}

		bool Remember(const Candidate& surface) noexcept
		{
			if (count == rows.size() || !surface.ref || !surface.base || !surface.source.cell ||
			    !surface.source.water || surface.source.kind != Kind::WaterActivator || surface.sweepBatch) return false;
			for (std::size_t i = 0; i < count; ++i)
				if (rows[i].ref == surface.ref) return false;
			rows[count++] = surface;
			return true;
		}

		[[nodiscard]] std::optional<Candidate> Confirm(const Candidate& current, bool detachedFromOwner) noexcept
		{
			if (!batch || !detachedFromOwner || !current.ref) return {};
			for (std::size_t i = 0; i < count; ++i) {
				auto& entry = rows[i];
				if (entry != current) continue;
				auto swept = entry;
				swept.sweepBatch = batch;
				entry = {};
				return swept;
			}
			return {};
		}
	};

	// One cut only. Never own a scene object or mark this as a handed destination.
	struct Pending
	{
		ID world{}, center{};
		std::vector<Candidate> ids;
		ID sweepBatch{};

		[[nodiscard]] std::vector<Candidate> Take(ID arrivedWorld, ID arrivedCell, bool enabled) noexcept
		{
			auto entries = std::exchange(ids, {});
			const bool match = enabled && world && center && world == arrivedWorld && center == arrivedCell;
			world = center = sweepBatch = 0;
			if (!match) entries.clear();
			return entries;
		}
	};
}
