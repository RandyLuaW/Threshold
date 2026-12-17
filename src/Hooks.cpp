#include "Hooks.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

// Pull Windows API strictly after CommonLib headers to avoid REX/W32 conflicts.
#include <Windows.h>

#include <array>
#include <cstring>
#include <filesystem>
#include <format>

namespace logger = SKSE::log;

namespace Portal::Hooks
{
	namespace
	{
		struct ModuleBounds
		{
			std::uintptr_t begin = 0;
			std::uintptr_t end = 0;
		};

		[[nodiscard]] ModuleBounds GetGameImageBounds()
		{
			const auto base = REL::Module::get().base();
			if (!base) {
				return {};
			}
			const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
			if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
				return {};
			}
			const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
			if (nt->Signature != IMAGE_NT_SIGNATURE) {
				return {};
			}
			return { base, base + nt->OptionalHeader.SizeOfImage };
		}

		[[nodiscard]] bool IsReadableMemory(std::uintptr_t a_addr, std::size_t a_size) noexcept
		{
			if (!a_addr || !a_size) {
				return false;
			}
			MEMORY_BASIC_INFORMATION info{};
			if (!::VirtualQuery(reinterpret_cast<LPCVOID>(a_addr), &info, sizeof(info))) {
				return false;
			}
			if (info.State != MEM_COMMIT) {
				return false;
			}
			const DWORD protect = info.Protect & 0xFFu;
			if (protect == PAGE_NOACCESS || (info.Protect & PAGE_GUARD) != 0) {
				return false;
			}
			const auto regionBegin = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
			const auto regionEnd = regionBegin + info.RegionSize;
			return a_addr >= regionBegin && a_size <= regionEnd - a_addr;
		}

		[[nodiscard]] std::uintptr_t FollowJumps(std::uintptr_t a_target)
		{
			for (int hop = 0; hop < 4; ++hop) {
				if (!IsReadableMemory(a_target, 6)) {
					break;
				}
				const auto* code = reinterpret_cast<const std::uint8_t*>(a_target);
				if (code[0] == 0xFF && code[1] == 0x25) {
					std::int32_t disp = 0;
					std::memcpy(&disp, code + 2, sizeof(disp));
					const auto slot = a_target + 6 + disp;
					if (!IsReadableMemory(slot, sizeof(std::uintptr_t))) {
						break;
					}
					a_target = *reinterpret_cast<const std::uintptr_t*>(slot);
				} else if (code[0] == 0xE9) {
					std::int32_t rel = 0;
					std::memcpy(&rel, code + 1, sizeof(rel));
					a_target = a_target + 5 + rel;
				} else {
					break;
				}
			}
			return a_target;
		}

		[[nodiscard]] std::string HexBytes(std::uintptr_t a_addr, std::size_t a_count)
		{
			if (!IsReadableMemory(a_addr, a_count)) {
				return "unreadable";
			}
			const auto* code = reinterpret_cast<const std::uint8_t*>(a_addr);
			std::string out;
			for (std::size_t i = 0; i < a_count; ++i) {
				if (i > 0) {
					out += ' ';
				}
				out += std::format("{:02X}", code[i]);
			}
			return out;
		}
	}

	std::string ModuleOf(std::uintptr_t a_address)
	{
		const auto modulePath = [](std::uintptr_t location) -> std::string {
			MEMORY_BASIC_INFORMATION info{};
			if (!location || !::VirtualQuery(reinterpret_cast<LPCVOID>(location), &info, sizeof(info)) ||
				info.Type != MEM_IMAGE || !info.AllocationBase) return {};
			std::array<wchar_t, MAX_PATH> file{};
			const auto size = ::GetModuleFileNameW(static_cast<HMODULE>(info.AllocationBase), file.data(), MAX_PATH);
			if (!size || size >= file.size()) return {};
			return std::filesystem::path(file.data()).filename().string();
		};
		auto result = modulePath(a_address);
		if (result.empty() && a_address) result = modulePath(FollowJumps(a_address));
		return result.empty() ? "external-stub" : result;
	}

	bool InGameText(std::uintptr_t a_address)
	{
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		const auto begin = text.address();
		const auto end = begin + text.size();
		return a_address >= begin && a_address < end;
	}

	bool VerifyCall(std::uintptr_t a_site, REL::RelocationID a_expected, std::string_view a_what)
	{
		if (!InGameText(a_site)) {
			logger::error("[Hooks] {}: site 0x{:X} outside game .text segment", a_what, a_site);
			return false;
		}
		const auto expectedAddr = a_expected.address();
		if (!expectedAddr) {
			logger::error("[Hooks] {}: failed to resolve expected ID {}", a_what, a_expected.id());
			return false;
		}
		const auto* code = reinterpret_cast<const std::uint8_t*>(a_site);
		if (code[0] != 0xE8) {
			std::string extra = "no jump";
			if (code[0] == 0xE9) {
				std::int32_t rel = 0;
				std::memcpy(&rel, code + 1, sizeof(rel));
				extra = ModuleOf(a_site + 5 + rel);
			} else if (code[0] == 0xFF && code[1] == 0x25) {
				std::int32_t disp = 0;
				std::memcpy(&disp, code + 2, sizeof(disp));
				const auto slot = a_site + 6 + disp;
				if (IsReadableMemory(slot, sizeof(std::uintptr_t))) {
					extra = ModuleOf(*reinterpret_cast<const std::uintptr_t*>(slot));
				}
			}
			logger::error("[Hooks] {}: expected 0xE8 call at 0x{:X}, found [{}] ({})",
				a_what, a_site, HexBytes(a_site, 8), extra);
			return false;
		}

		std::int32_t rel = 0;
		std::memcpy(&rel, code + 1, sizeof(rel));
		const auto rawTarget = a_site + 5 + rel;
		if (rawTarget == expectedAddr) {
			return true;
		}

		const auto [imgBegin, imgEnd] = GetGameImageBounds();
		const auto resolved = FollowJumps(rawTarget);
		if (resolved == expectedAddr) {
			return true;
		}
		if (rawTarget >= imgBegin && rawTarget < imgEnd && resolved >= imgBegin && resolved < imgEnd) {
			logger::error("[Hooks] {}: call at +0x{:X} points to game +0x{:X} instead of ID {} (+0x{:X})",
				a_what, a_site - imgBegin, resolved - imgBegin, a_expected.id(), expectedAddr - imgBegin);
			return false;
		}

		logger::info("[Hooks] {}: call site already redirected via {} -- chaining", a_what, ModuleOf(rawTarget));
		return true;
	}

	bool VerifyUnloadPrologue(std::uintptr_t a_addr, std::string_view a_what)
	{
		if (!InGameText(a_addr)) {
			logger::error("[Hooks] {}: address 0x{:X} outside game .text segment", a_what, a_addr);
			return false;
		}
		const auto* code = reinterpret_cast<const std::uint8_t*>(a_addr);
		if (code[0] == 0xE9 || code[0] == 0xFF) {
			logger::error("[Hooks] {}: already patched by {} [{}]", a_what, ModuleOf(a_addr), HexBytes(a_addr, 12));
			return false;
		}
		if (code[0] != 0x48 || code[1] != 0x85 || code[2] != 0xD2 || code[3] != 0x0F || code[4] != 0x84) {
			logger::error("[Hooks] {}: unexpected prologue bytes [{}]", a_what, HexBytes(a_addr, 12));
			return false;
		}
		std::int32_t toEnd = 0;
		std::memcpy(&toEnd, code + 5, sizeof(toEnd));
		if (toEnd <= 0 || toEnd > 0x10000 || !InGameText(a_addr + 9 + toEnd) || code[9 + toEnd] != 0xC3) {
			logger::error("[Hooks] {}: jz target (+0x{:X}) does not land on ret [{}]", a_what, toEnd, HexBytes(a_addr, 12));
			return false;
		}
		return true;
	}
}
