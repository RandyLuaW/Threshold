#pragma once

#include <RE/Skyrim.h>
#include <REL/Relocation.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace Portal::Hooks
{
	// Resolves version-specific offsets across the 4 Skyrim SE/AE layout epochs:
	//   SE 1.5.97 | AE < 1.6.629 (1.6.353) | AE 1.6.629..1.7.98 (1.6.1170) | AE >= 1.7.99 (1.7.104)
	template <class T = std::ptrdiff_t>
	[[nodiscard]] T Offset(
		std::type_identity_t<T> a_se,
		std::type_identity_t<T> a_ae353,
		std::type_identity_t<T> a_ae1170,
		std::type_identity_t<T> a_ae1799) noexcept
	{
		if (!REL::Module::IsAE()) {
			return a_se;
		}
		const auto version = REL::Module::get().version();
		if (version < REL::Version{ 1, 6, 629, 0 }) {
			return a_ae353;
		}
		return version >= REL::Version{ 1, 7, 99, 0 } ? a_ae1799 : a_ae1170;
	}

	// Returns module filename owning `a_address` (following up to 4 JMP stubs).
	[[nodiscard]] std::string ModuleOf(std::uintptr_t a_address);

	// True if `a_address` lies within SkyrimSE.exe's executable `.text` section.
	[[nodiscard]] bool InGameText(std::uintptr_t a_address);

	// Verifies a relative `0xE8` call site at `a_site` targets `a_expected` (or an external DLL
	// hook chained onto it). Never aborts/debugbreaks the game; logs diagnostic hex bytes on mismatch.
	[[nodiscard]] bool VerifyCall(std::uintptr_t a_site, REL::RelocationID a_expected, std::string_view a_what);

	// Verifies `TES::UnloadCell` (SE 13623 / AE 13721) begins with `test rdx, rdx / jz rel32 ... ret`
	// so our 9-byte prologue trampoline patch stays safe.
	[[nodiscard]] bool VerifyUnloadPrologue(std::uintptr_t a_addr, std::string_view a_what);
}
