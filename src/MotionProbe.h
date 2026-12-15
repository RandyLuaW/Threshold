#pragma once

#include <chrono>
#include <cstdint>

namespace Portal::MotionProbe
{
	struct Frame
	{
		std::uint32_t cut{}, settleFrame{}, slot{}, cpuFix{}, mergedFix{};
		bool worldMotion{};
	};

	// Transition producers publish values only. GPU work stays inside RenderWorld.
	void Configure(bool enabled, bool verbose) noexcept;
	void RequestReset() noexcept;
	void OpenPreview(bool exterior, std::uint32_t door, std::uint32_t cell) noexcept;
	void ClosePreview() noexcept;
	void HotCut(std::uint32_t cell) noexcept;

	// Arm from PlayerCharacter::Update or synchronous arrival. Only that thread can
	// consume the pass. A player view or session reset cancels it.
	void SetWorldMotionDue(bool due) noexcept;

	// Optional CPU metadata for a world pass nested under the original PlayerView hook.
	class PlayerScope final
	{
	public:
		explicit PlayerScope(Frame frame) noexcept;
		~PlayerScope() noexcept;
		PlayerScope(const PlayerScope&) = delete;
		PlayerScope& operator=(const PlayerScope&) = delete;
	private:
		Frame data;
		const Frame* previous;
		std::uint64_t atEntry;
	};

	class View final
	{
	public:
		using WorldStep = Frame (*)();
		explicit View(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now(),
		              WorldStep prepare = nullptr) noexcept;
		~View() noexcept;
		View(const View&) = delete;
		View& operator=(const View&) = delete;
	private:
		friend class PlayerScope;
		View(std::chrono::steady_clock::time_point now, bool late, WorldStep prepare) noexcept;
		bool owner{}, restoreSelection{}, world{};
	};

	enum class Stage : unsigned { composite, world, view };
	bool Sampling() noexcept;
	void Capture(Stage stage, bool menu, float width, float height) noexcept;
}
