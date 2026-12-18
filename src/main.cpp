#include "Config.h"
#include "LoadingFlowBridge.h"
#include "MotionProbe.h"
#include "PortalMenu.h"
#include "NativeRenderLite.h"
#include "RemoteCellLite.h"
#include "Scanner.h"
#include "SeamlessTravel.h"
#include "WeatherPreview.h"

#include <RE/Skyrim.h>
#include <SKSE/SKSE.h>

#include <spdlog/sinks/basic_file_sink.h>

namespace logger = SKSE::log;
using namespace std::literals;

namespace
{
	bool Enqueue(Portal::Menu::Job job)
	{
		if (auto* tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([job]() { job(); });
			return true;
		}
		return false;
	}

	void RegisterPortalMenu()
	{
		using namespace Portal;
		const bool bound = Bridge::IsBound();
		Menu::Register(Enqueue, {
			.bound = bound,
			.hostEnabled = bound && (Bridge::GetStateFlags() & kLF_State_PluginEnabled) != 0,
			.hooks = bound && Scanner::HooksReady() && RemoteCellLite::HooksReady() && SeamlessTravel::HooksReady(),
			.renderer = NativeRenderLite::Ready(),
			.exterior = RemoteCellLite::ExteriorSupported()
		});
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) {
			return;
		}
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostPostLoad: {
			Portal::NativeRenderLite::InstallPreD3DHooks();
			break;
		}
		case SKSE::MessagingInterface::kDataLoaded: {
			struct LogFlusher
			{
				~LogFlusher()
				{
					if (auto log = spdlog::default_logger()) {
						log->flush();
					}
				}
			} flushOnExit;
			logger::info("[Init] kDataLoaded begin (runtime={})", REL::Module::get().version().string());
			Portal::Config::Load();
			Portal::MotionProbe::Configure(Portal::Config::Get().enabled && Portal::Config::Get().gpuMotionProbe, Portal::Config::Get().verboseLog);
			if (!Portal::Config::Get().enabled) {
				logger::info("[Init] Threshold disabled via INI");
				RegisterPortalMenu();
				return;
			}
			if (!Portal::Bridge::Bind(&Portal::Scanner::OnDoorIntercept, &Portal::Scanner::OnLoadingFlowTransition)) {
				logger::warn("[Init] Companion API bind failed. Threshold staying dormant");
				RegisterPortalMenu();
				return;
			}
			Portal::WeatherPreview::Initialize();
			if (!Portal::RemoteCellLite::InstallHooks() ||
				!Portal::SeamlessTravel::InstallHooks() ||
				!Portal::Scanner::InstallHooks()) {
				logger::error("[Init] One or more core M1 hooks failed verification; unregistering interceptor cleanly");
				Portal::Bridge::Shutdown();
				RegisterPortalMenu();
				return;
			}
			const bool maskOk = Portal::NativeRenderLite::InstallHooks();
			RegisterPortalMenu();
			logger::info("[Init] Threshold M2 active (nativeMask={}, enableLiveDoorway={}, autoFallbackClip={})",
				maskOk, Portal::Config::Get().enableLiveDoorway, Portal::Config::Get().autoFallbackClipMask);
			break;
		}

		case SKSE::MessagingInterface::kPreLoadGame:
		case SKSE::MessagingInterface::kNewGame:
			Portal::Scanner::OnGameLoadOrReset();
			break;

		case SKSE::MessagingInterface::kPostLoadGame:
			Portal::Config::Load();
			Portal::Menu::Reset();
			Portal::MotionProbe::Configure(Portal::Config::Get().enabled && Portal::Config::Get().gpuMotionProbe, Portal::Config::Get().verboseLog);
			Portal::Scanner::OnGameLoadOrReset();
			break;

		default:
			break;
		}
	}
}

SKSEPluginInfo(
	.Version = REL::Version{ 1, 0, 0, 0 },
	.Name = "Threshold"sv,
	.Author = "RandyLua"sv,
	.SupportEmail = ""sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary,
	.MinimumSKSEVersion = REL::Version{ 0, 2, 0, 20 })

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);

	auto path = logger::log_directory();
	if (!path) {
		return false;
	}
	*path /= "Threshold.log"sv;

	auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
	auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
	log->set_level(spdlog::level::info);
	log->flush_on(spdlog::level::warn);
	spdlog::set_default_logger(std::move(log));
	spdlog::set_pattern("[%H:%M:%S.%e] [%l] %v");

	logger::info("Threshold v" THRESHOLD_VERSION_STR " initializing (runtime={}, requires LoadingFlow Companion API v{})...",
		REL::Module::get().version().string(), LOADINGFLOW_API_VERSION);
	if (auto cur = spdlog::default_logger()) {
		cur->flush();
	}

	// Reserve SKSE trampoline during SKSEPluginLoad before other plugins exhaust the shared branch pool.
	SKSE::AllocTrampoline(2048);

	if (auto* messaging = SKSE::GetMessagingInterface()) {
		messaging->RegisterListener(OnMessage);
	}
	return true;
}
