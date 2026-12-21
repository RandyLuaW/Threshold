#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Portal::WeatherPreview
{
	// Legacy DIAL_NAT.esp fixture metadata preserved for existing offline replay tests.
	constexpr std::array<std::string_view, 7> kFiles{
		"Skyrim.esm", "Dragonborn.esm", "DIAL.esp", "Update.esm", "Dawnguard.esm", "NAT-ENB.esp", "DIAL_NAT.esp"
	};
	constexpr std::size_t kCount = 80;
	constexpr std::uint32_t kDialMarkerLocalFormID = 0x000E12u;

	struct Record
	{
		std::uint32_t host, outside;
	};
	using Mapping = std::array<Record, kCount>;

	struct RawPlugin
	{
		// Masters from TES4 MAST subrecords in order, followed by the plugin's own filename at the back.
		std::vector<std::string> files;
		std::vector<Record>      rows;
	};

	namespace Detail
	{
		inline bool IEquals(std::string_view a, std::string_view b) noexcept
		{
			if (a.size() != b.size()) return false;
			for (std::size_t i = 0; i < a.size(); ++i) {
				if (std::tolower(static_cast<unsigned char>(a[i])) !=
					std::tolower(static_cast<unsigned char>(b[i]))) {
					return false;
				}
			}
			return true;
		}

		inline std::uint16_t U16(std::span<const unsigned char> data, std::size_t pos) noexcept
		{
			std::uint16_t v{};
			std::memcpy(&v, data.data() + pos, sizeof(v));
			return v;
		}

		inline std::uint32_t U32(std::span<const unsigned char> data, std::size_t pos) noexcept
		{
			std::uint32_t v{};
			std::memcpy(&v, data.data() + pos, sizeof(v));
			return v;
		}

		inline bool ParseDialMarkerVmad(std::span<const unsigned char> vmad, std::vector<Record>& outRows)
		{
			if (vmad.size() < 6) return false;
			const std::uint16_t version = U16(vmad, 0);
			const std::uint16_t objFmt = U16(vmad, 2);
			const std::uint16_t scriptCount = U16(vmad, 4);
			if ((version != 4u && version != 5u) || (objFmt != 1u && objFmt != 2u) || scriptCount > 256u) {
				return false;
			}
			std::size_t pos = 6;
			auto readObjFormID = [&](std::uint32_t& fid) -> bool {
				if (pos + 8 > vmad.size()) return false;
				fid = (objFmt == 2u) ? U32(vmad, pos + 4) : U32(vmad, pos);
				pos += 8;
				return true;
			};

			for (std::uint16_t si = 0; si < scriptCount; ++si) {
				if (pos + 2 > vmad.size()) return false;
				const std::uint16_t nameLen = U16(vmad, pos);
				pos += 2;
				if (pos + nameLen > vmad.size()) return false;
				const std::string_view scriptName(reinterpret_cast<const char*>(vmad.data() + pos), nameLen);
				pos += nameLen;
				if (version >= 5u) {
					if (pos + 1 > vmad.size()) return false;
					pos += 1;  // script status
				}
				if (pos + 2 > vmad.size()) return false;
				const std::uint16_t propCount = U16(vmad, pos);
				pos += 2;
				if (propCount > 1024u) return false;

				const bool isDial = IEquals(scriptName, "DIAL_MarkerScript");
				std::vector<std::uint32_t> dialWeathers;
				std::vector<std::uint32_t> weathers;
				bool scriptOk = true;

				for (std::uint16_t pi = 0; pi < propCount; ++pi) {
					if (pos + 2 > vmad.size()) {
						scriptOk = false;
						break;
					}
					const std::uint16_t propLen = U16(vmad, pos);
					pos += 2;
					if (pos + propLen + 1 + (version >= 5u ? 1u : 0u) > vmad.size()) {
						scriptOk = false;
						break;
					}
					const std::string_view propName(reinterpret_cast<const char*>(vmad.data() + pos), propLen);
					pos += propLen;
					const std::uint8_t propType = vmad[pos++];
					if (version >= 5u) {
						pos += 1;  // property status
					}

					switch (propType) {
					case 1: {  // Object
						std::uint32_t ignored{};
						if (!readObjFormID(ignored)) scriptOk = false;
						break;
					}
					case 2: {  // String
						if (pos + 2 > vmad.size()) { scriptOk = false; break; }
						const std::uint16_t slen = U16(vmad, pos);
						pos += 2;
						if (pos + slen > vmad.size()) { scriptOk = false; break; }
						pos += slen;
						break;
					}
					case 3:  // Int32
					case 4:  // Float32
						if (pos + 4 > vmad.size()) scriptOk = false;
						else pos += 4;
						break;
					case 5:  // Bool
						if (pos + 1 > vmad.size()) scriptOk = false;
						else pos += 1;
						break;
					case 11: {  // Object array
						if (pos + 4 > vmad.size()) { scriptOk = false; break; }
						const std::uint32_t cnt = U32(vmad, pos);
						pos += 4;
						if (cnt > 4096u || pos + static_cast<std::size_t>(cnt) * 8u > vmad.size()) {
							scriptOk = false;
							break;
						}
						const bool wantDial = isDial && IEquals(propName, "DIALWeathers");
						const bool wantOut = isDial && IEquals(propName, "Weathers");
						if (wantDial) dialWeathers.reserve(cnt);
						if (wantOut) weathers.reserve(cnt);
						for (std::uint32_t k = 0; k < cnt; ++k) {
							std::uint32_t fid{};
							if (!readObjFormID(fid)) { scriptOk = false; break; }
							if (wantDial) dialWeathers.push_back(fid);
							else if (wantOut) weathers.push_back(fid);
						}
						break;
					}
					case 12: {  // String array
						if (pos + 4 > vmad.size()) { scriptOk = false; break; }
						const std::uint32_t cnt = U32(vmad, pos);
						pos += 4;
						if (cnt > 4096u) { scriptOk = false; break; }
						for (std::uint32_t k = 0; k < cnt; ++k) {
							if (pos + 2 > vmad.size()) { scriptOk = false; break; }
							const std::uint16_t slen = U16(vmad, pos);
							pos += 2;
							if (pos + slen > vmad.size()) { scriptOk = false; break; }
							pos += slen;
						}
						break;
					}
					case 13:  // Int32 array
					case 14: {  // Float32 array
						if (pos + 4 > vmad.size()) { scriptOk = false; break; }
						const std::uint32_t cnt = U32(vmad, pos);
						pos += 4;
						if (cnt > 4096u || pos + static_cast<std::size_t>(cnt) * 4u > vmad.size()) {
							scriptOk = false;
							break;
						}
						pos += static_cast<std::size_t>(cnt) * 4u;
						break;
					}
					case 15: {  // Bool array
						if (pos + 4 > vmad.size()) { scriptOk = false; break; }
						const std::uint32_t cnt = U32(vmad, pos);
						pos += 4;
						if (cnt > 4096u || pos + cnt > vmad.size()) { scriptOk = false; break; }
						pos += cnt;
						break;
					}
					default:
						scriptOk = false;
						break;
					}
					if (!scriptOk) break;
				}

				if (isDial && !dialWeathers.empty() && dialWeathers.size() == weathers.size()) {
					outRows.clear();
					outRows.reserve(dialWeathers.size());
					for (std::size_t i = 0; i < dialWeathers.size(); ++i) {
						outRows.push_back({ dialWeathers[i], weathers[i] });
					}
					return true;
				}
				if (!scriptOk) return false;
			}
			return false;
		}

		inline bool ParseRefrSubrecords(std::span<const unsigned char> body, std::vector<Record>& outRows)
		{
			std::size_t pos = 0;
			std::uint32_t extendedSize = 0;
			bool hasExtended = false;
			while (pos + 6 <= body.size()) {
				const std::string_view tag(reinterpret_cast<const char*>(body.data() + pos), 4);
				const std::uint16_t rawLen = U16(body, pos + 4);
				pos += 6;
				const std::size_t subLen = hasExtended ? static_cast<std::size_t>(extendedSize) : static_cast<std::size_t>(rawLen);
				hasExtended = false;
				if (pos + subLen > body.size()) return false;
				if (tag == "XXXX") {
					if (subLen != 4) return false;
					extendedSize = U32(body, pos);
					hasExtended = true;
				} else if (tag == "VMAD") {
					if (ParseDialMarkerVmad(body.subspan(pos, subLen), outRows)) {
						return true;
					}
				}
				pos += subLen;
			}
			return false;
		}

		inline void ScanRecords(
			std::span<const unsigned char> bytes,
			std::size_t                    start,
			std::size_t                    end,
			std::uint32_t                  preferredLocalFormID,
			int                            depth,
			std::vector<Record>&           exactMatch,
			std::vector<Record>&           anyMatch)
		{
			if (depth > 16 || !exactMatch.empty()) return;
			std::size_t pos = start;
			while (pos + 24 <= end) {
				const std::string_view tag(reinterpret_cast<const char*>(bytes.data() + pos), 4);
				const std::uint32_t sz = U32(bytes, pos + 4);
				if (tag == "GRUP") {
					if (sz < 24u || sz > end - pos) return;
					ScanRecords(bytes, pos + 24, pos + sz, preferredLocalFormID, depth + 1, exactMatch, anyMatch);
					if (!exactMatch.empty()) return;
					pos += sz;
					continue;
				}
				const std::uint32_t flags = U32(bytes, pos + 8);
				const std::uint32_t fid = U32(bytes, pos + 12);
				if (sz > end - (pos + 24)) return;
				const auto body = bytes.subspan(pos + 24, sz);
				pos += 24 + sz;

				if (tag != "REFR" || (flags & 0x00040000u) != 0u) continue;
				const bool isPreferred = preferredLocalFormID != 0u && (fid & 0x00FFFFFFu) == preferredLocalFormID;
				if (!isPreferred && !anyMatch.empty()) continue;

				std::vector<Record> parsed;
				if (ParseRefrSubrecords(body, parsed)) {
					if (isPreferred) {
						exactMatch = std::move(parsed);
						return;
					}
					if (anyMatch.empty()) {
						anyMatch = std::move(parsed);
					}
				}
			}
		}
	}

	// Universal read-only TES4 + REFR/VMAD parser for any DIAL patch plugin (Vanilla DIAL, NAT, Cathedral,
	// Obsidian, Azurite, Vivid, custom/merged patches). Reads only serialized TES4 MAST and DIAL_MarkerScript
	// Weathers[] / DIALWeathers[] object arrays — never touches Papyrus VM state.
	inline std::optional<RawPlugin> DecodePlugin(
		std::span<const unsigned char> bytes,
		std::string_view               selfName,
		std::uint32_t                  preferredLocalFormID = kDialMarkerLocalFormID)
	{
		if (bytes.size() < 24 || std::memcmp(bytes.data(), "TES4", 4) != 0) return {};
		const std::uint32_t tes4Size = Detail::U32(bytes, 4);
		if (tes4Size > bytes.size() - 24) return {};

		RawPlugin out;
		std::size_t pos = 24;
		const std::size_t tes4End = 24 + static_cast<std::size_t>(tes4Size);
		while (pos + 6 <= tes4End) {
			const std::string_view tag(reinterpret_cast<const char*>(bytes.data() + pos), 4);
			const std::uint16_t subLen = Detail::U16(bytes, pos + 4);
			pos += 6;
			if (pos + subLen > tes4End) return {};
			if (tag == "MAST") {
				std::size_t n = subLen;
				while (n > 0 && bytes[pos + n - 1] == 0) --n;
				out.files.emplace_back(reinterpret_cast<const char*>(bytes.data() + pos), n);
			}
			pos += subLen;
		}
		out.files.emplace_back(selfName);

		std::vector<Record> exactMatch;
		std::vector<Record> anyMatch;
		Detail::ScanRecords(bytes, tes4End, bytes.size(), preferredLocalFormID, 0, exactMatch, anyMatch);
		out.rows = !exactMatch.empty() ? std::move(exactMatch) : std::move(anyMatch);
		if (out.rows.empty()) return {};
		return out;
	}

	inline std::optional<RawPlugin> ReadPlugin(
		std::istream&    stream,
		std::string_view selfName,
		std::uint32_t    preferredLocalFormID = kDialMarkerLocalFormID)
	{
		if (!stream) return {};
		stream.seekg(0, std::ios::end);
		const auto endPos = stream.tellg();
		if (endPos < std::streampos(24) || endPos > std::streampos(64 * 1024 * 1024)) return {};
		std::vector<unsigned char> data(static_cast<std::size_t>(endPos));
		stream.seekg(0, std::ios::beg);
		if (!stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return {};
		return DecodePlugin(data, selfName, preferredLocalFormID);
	}

	template <class Lookup>
	std::optional<std::vector<Record>> ResolvePlugin(const RawPlugin& raw, Lookup lookup)
	{
		if (raw.files.empty() || raw.rows.empty()) return {};
		const std::size_t masterCount = raw.files.size() - 1;
		auto resolve = [&](std::uint32_t id) -> std::uint32_t {
			const std::size_t idx = static_cast<std::size_t>(id >> 24);
			const std::string_view plugin = idx < masterCount ? std::string_view(raw.files[idx]) : std::string_view(raw.files.back());
			return lookup(id & 0x00FFFFFFu, plugin);
		};
		std::vector<Record> result;
		result.reserve(raw.rows.size());
		for (const auto& row : raw.rows) {
			const std::uint32_t host = resolve(row.host);
			const std::uint32_t outside = resolve(row.outside);
			if (!host || !outside || host == outside) return {};
			bool duplicate = false;
			for (const auto& prev : result) {
				if (prev.host == host) {
					if (prev.outside != outside) return {};
					duplicate = true;
					break;
				}
			}
			if (!duplicate) {
				result.push_back({ host, outside });
			}
		}
		if (result.empty()) return {};
		return result;
	}

	// Legacy fixed-size wrapper retained for existing DIAL_NAT.esp offline replay tests.
	inline std::optional<Mapping> Decode(std::span<const unsigned char> bytes)
	{
		const auto parsed = DecodePlugin(bytes, "DIAL_NAT.esp", kDialMarkerLocalFormID);
		if (!parsed || parsed->rows.size() != kCount || parsed->files.size() != kFiles.size()) return {};
		for (std::size_t i = 0; i < kFiles.size(); ++i) {
			if (!Detail::IEquals(parsed->files[i], kFiles[i])) return {};
		}
		Mapping rows{};
		for (std::size_t i = 0; i < kCount; ++i) {
			rows[i] = parsed->rows[i];
			if ((rows[i].host >> 24) >= kFiles.size() || (rows[i].outside >> 24) >= kFiles.size()) return {};
		}
		return rows;
	}

	inline std::optional<Mapping> ReadMapping(std::istream& stream)
	{
		if (!stream) return {};
		const auto size = stream.tellg();
		if (size < std::streampos(24) || size > std::streampos(64 * 1024 * 1024)) return {};
		std::vector<unsigned char> data(static_cast<std::size_t>(size));
		stream.seekg(0);
		if (!stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()))) return {};
		return Decode(data);
	}

	template <class Lookup>
	std::optional<Mapping> Resolve(const Mapping& rows, Lookup lookup)
	{
		auto resolve = [&](std::uint32_t id) {
			return lookup(id & 0xFFFFFFu, kFiles[id >> 24]);
		};
		Mapping result{};
		for (std::size_t i = 0; i < rows.size(); ++i) {
			auto& row = result[i];
			row = { resolve(rows[i].host), resolve(rows[i].outside) };
			if (!row.host || !row.outside || row.host == row.outside) return {};
			for (std::size_t j = 0; j < i; ++j)
				if (result[j].host == row.host) return {};
		}
		return result;
	}

	struct State
	{
		std::uint32_t current{}, last{}, forced{};
		float blend{};
		bool Stable() const noexcept
		{
			return current && !last && (!forced || forced == current) && blend == 1.0f;
		}
	};

	enum class Choice { legacy, matched, missing, different, blending };
	inline Choice Select(bool enabled, bool interiorExit, const State& host, std::uint32_t target,
		const State* recent) noexcept
	{
		if (!enabled || !interiorExit || !host.Stable() || !target) return Choice::legacy;
		if (!recent) return Choice::missing;
		if (!recent->Stable()) return Choice::blending;
		return recent->current == target ? Choice::matched : Choice::different;
	}

	struct Resolution
	{
		Choice        choice{ Choice::legacy };
		std::uint32_t target{};        // Effective exterior weather FormID (DIAL-resolved or direct sky weather)
		bool          fromOutgoing{};  // True when guarding DIAL's 0.8..4.5s post-entry snap window using host.last
	};

	// Resolves the exterior weather for both DIAL and non-DIAL setups, including DIAL's entry transition
	// window (where Skyrim blends toward a random DIAL weather while host.last still holds the real outdoor
	// weather that DIAL_MarkerScript::OnCellDetach() will restore via Weather.GetOutgoingWeather()).
	inline Resolution ResolveTarget(
		bool         enabled,
		bool         interiorExit,
		const State& host,
		std::uint32_t mappedCurrent,
		std::uint32_t mappedLast,
		bool         lastIsKnownOutdoor,
		const State* recent) noexcept
	{
		auto pickFallback = [&]() noexcept -> std::uint32_t {
			if (host.last && host.blend >= 0.0f && host.blend < 0.5f) return host.last;
			return host.current ? host.current : host.last;
		};
		auto matchRecent = [&](std::uint32_t extID) noexcept -> Choice {
			if (!recent) return Choice::missing;
			if (!recent->Stable()) return Choice::blending;
			return recent->current == extID ? Choice::matched : Choice::different;
		};

		if (!enabled || !interiorExit) {
			return { Choice::legacy, pickFallback(), false };
		}
		if (host.Stable()) {
			if (mappedCurrent) {
				return { matchRecent(mappedCurrent), mappedCurrent, false };
			}
			return { Choice::legacy, host.current, false };
		}

		const bool validBlend = host.blend >= 0.0f && host.blend <= 1.0f;
		if (validBlend && host.last) {
			// DIAL entry transition: current is a transient DIAL proxy weather, while last is the real
			// outdoor weather we just walked in from (not a DIAL proxy). Hold last until DIAL snaps.
			if (mappedCurrent && !mappedLast && (lastIsKnownOutdoor || (recent && recent->current == host.last))) {
				return { matchRecent(host.last), host.last, true };
			}
			// DIAL mid-interior transition between two DIAL proxy weathers: keep tracking the outdoor pair.
			if (mappedCurrent && mappedLast) {
				const std::uint32_t chosen = (host.blend >= 0.5f) ? mappedCurrent : mappedLast;
				return { matchRecent(chosen), chosen, false };
			}
		}
		return { Choice::legacy, pickFallback(), false };
	}

	constexpr bool Replace(Choice choice) noexcept
	{
		return choice != Choice::legacy && choice != Choice::matched;
	}

	// At most one sample per update. Never replay missed deadlines after a hitch.
	struct Schedule
	{
		static constexpr std::array times{ 50, 100, 200, 350, 550, 800, 1100, 1500, 2000, 2500, 3100, 3800, 4500, 5000 };
		std::size_t index{};
		bool Due(std::int64_t ms) noexcept
		{
			if (index >= times.size() || ms < times[index]) return false;
			do {
				++index;
			} while (index < times.size() && ms >= times[index]);
			return ms <= 5250;
		}
		bool Done() const noexcept { return index == times.size(); }
	};
}
