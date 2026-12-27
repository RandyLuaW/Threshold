// Exercise the actual draw callback with an offline widget backend and a temporary INI.
// The DLL never includes this harness and no game or framework is loaded.
#include "../src/PortalMenu.cpp"
#include <iostream>
#include <stdexcept>
#include <thread>
#include <sstream>

namespace fs = std::filesystem;
namespace Portal::Menu
{
	namespace
	{
		int checks{};
		void Check(bool good, const char* reason)
		{
			if (!good) throw std::runtime_error(reason);
			++checks;
		}

		std::string GetBytes(const fs::path& p)
		{
			std::ifstream in(p, std::ios::binary);
			return { std::istreambuf_iterator<char>(in), {} };
		}

		void Write(const fs::path& p, const std::string& bytes)
		{
			std::ofstream out(p, std::ios::binary);
			out << bytes;
			if (!out) throw std::runtime_error("fixture write");
		}

		std::string action;
		std::string page;
		void (__stdcall* drawPage)(){};
		Job queued{};
		unsigned tabs{};
		bool Click(const char* k)
		{
			if (action != k) return false;
			action.clear();
			return true;
		}

		void Mock()
		{
			submit = [](Job job) { queued = job; return true; };
			ui.tabs = [](const char*, int) { return true; };
			ui.tab = [](const char*, bool*, int) { ++tabs; return true; };
			ui.endTab = ui.endTabs = ui.endDisabled = ui.endWrap = ui.spacing = ui.separator = []() {};
			ui.check = [](const char* k, bool* b) { if (!Click(k)) return false; *b = !*b; return true; };
			ui.button = [](const char* k, Size) { return Click(k); };
			ui.disabled = [](bool) {};
			ui.width = ui.wrap = [](float) {};
			ui.text = [](const char*, const char*) {};
			ui.title = [](const char*) {};
			ui.line = [](float, float) {};
			ui.slide = [](const char* k, float* x, float, float, const char*, int) {
				if (!Click(k)) return false;
				*x = 750;
				return true;
			};
			ui.add = [](const char* path, void (__stdcall* callback)()) {
				page = path;
				drawPage = callback;
			};
			RegisterPage();
			Check(Registered() && page == "Threshold/Settings" && drawPage, "English section registration");
		}

		void Press(const char* key)
		{
			tabs = 0;
			action = L(key);
			drawPage();
			Check(tabs == 4 && action.empty(), "tab or widget missing");
		}
	}

	void Test(const fs::path& ini, const fs::path& zh)
	{
		fs::path path(Config::IniPath);
		fs::create_directories(path.parent_path());
		fs::copy_file(ini, path);
		const auto legacy = path.parent_path() / "LoadingFlowPortal.ini";
		const std::string oldConfig = "[General]\nbEnabled=0\n";
		Write(legacy, oldConfig);
		auto original = GetBytes(path);
		Config::Load();
		const auto active = Config::Get();
		Check(active.openShaders227 && active.dialWeatherPreview && active.previewPhysics && active.npcDoorTravel && active.skipVerticalDoors,
		      "packaged defaults enable unified preview physics, npc door travel, weather, lighting and vertical door skip");
		Check(!active.verboseLog && !active.gpuMotionProbe, "quiet defaults");
		Check(active.worldMotionFallback && active.sparseMotionTraversal && active.recoverColdStatics &&
		      active.recoverBorrowedModels && active.recoverColdTrees && active.exteriorSwitchDebounce &&
		      active.interiorActorPreviewCull && active.interiorActorAperture && active.riverwoodFrame &&
		      active.skipArcadiaWithAssetDoctor, "internalized stable defaults stay active");
		{
			Config::Settings minimal{};
			std::istringstream minimalIni("[General]\nbEnabled=1\n");
			Check(Config::Parse(minimalIni, minimal) && minimal.previewPhysics && minimal.npcDoorTravel && minimal.openShaders227 &&
			      minimal.dialWeatherPreview && minimal.skipVerticalDoors && !minimal.verboseLog && !minimal.gpuMotionProbe,
			      "minimal INI inherits clean defaults");
			Config::Settings optOut{};
			std::istringstream disabled("[General]\nbOpenShaders227=0\nbDialWeatherPreview=0\nbVerboseLog=1\n"
			                            "[PreAttach]\nbSkipVerticalDoors=0\n[PortalM2]\nbPreviewPhysics=0\nbNpcDoorTravel=0\n");
			Check(Config::Parse(disabled, optOut) && !optOut.openShaders227 && !optOut.dialWeatherPreview &&
			      optOut.verboseLog && !optOut.skipVerticalDoors && !optOut.previewPhysics && !optOut.npcDoorTravel,
			      "kept switches can each be disabled independently");
			Config::Settings legacyIgnored{};
			std::istringstream legacyKeys("[General]\nbInnGrounding=1\nbTraceInnGrounding=1\nbTraceFrameClip=1\n"
			                              "[PreAttach]\nbStepInnStreetPreview=0\nbBanneredMareHostExit=1\nbTraceInnDoor=1\n"
			                              "[PortalM2]\nbStepExteriorHavok=1\n");
			Check(Config::Parse(legacyKeys, legacyIgnored) && legacyIgnored.previewPhysics && !legacyIgnored.verboseLog,
			      "obsolete probe and Bannered-Mare-only INI keys are harmlessly ignored");
		}
		Check(active.enabled && Values::Read(active) == Values{}, "packaged recommendations with old INI present");
		Check(active.recoverCityGateFallback && active.recoverBorrowedModels, "r20 recovery defaults");
		Register(nullptr, {});
		Check(!Registered(), "absence of framework");
		Check(!ui.Bind(GetModuleHandleW(L"kernel32.dll")), "reject incomplete module");
		Mock();
		state.Sync(active);
		const Status idle{ .bound = true, .hostEnabled = true, .hooks = true, .renderer = true, .exterior = true };
		Update(idle);
		Press("gpu");
		Press("interior");
		Check(GetBytes(path) == original && !queued && !Config::Get().gpuMotionProbe, "draft only");
		Press("save");
		Check(queued && GetBytes(path) == original, "I/O deferred");
		queued();
		Check(state.result == Result::Waiting && GetBytes("Data/SKSE/Plugins/Threshold.ini.bak") == original, "backup");
		Check(GetBytes(legacy) == oldConfig, "old INI untouched");
		auto edited = GetBytes(path);
		auto exact = original;
		exact.replace(exact.find("bGpuMotionProbe=0"), 17, "bGpuMotionProbe=1");
		exact.replace(exact.find("fPreAttachDistance=350.0"), 24, "fPreAttachDistance=750");
		Check(edited == exact, "unedited bytes preserved");
		for (const auto& status : { Status{ .door = 1 }, Status{ .cell = 1 }, Status{ .merged = true }, Status{ .busy = true } }) {
			Check(!Update(status) && !Config::Get().gpuMotionProbe && state.Pending(), "defer during travel");
		}
		Check(Update(idle) && Config::Get().gpuMotionProbe && Config::Get().detachDistance == 830.f, "apply once");
		Check(!Update(idle), "no repeat");
		Config::Load();
		Reset();
		Check(state.active.preAttachDistance == 750 && state.active.recoverCityGateFallback, "persisted after load");
		Press("defaults");
		Press("save");
		queued();
		Check(Update(idle) && Config::Get().detachDistance == 550 && !Config::Get().gpuMotionProbe, "restore hysteresis");
		Press("skip");
		Press("undo");
		Check(!state.Dirty(), "undo draft");
		Write(path,edited);
		Press("verbose");
		Press("save");
		queued();
		Check(state.result == Result::Conflict && GetBytes(path) == edited, "external edit wins");
		Press("reload");
		queued();
		Check(Update(idle) && !state.Dirty() && Config::Get().gpuMotionProbe, "reload");
		Check(Config::Get().openShaders227 && Config::Get().dialWeatherPreview && Config::Get().previewPhysics &&
		      Config::Get().npcDoorTravel && Config::Get().skipVerticalDoors && !Config::Get().verboseLog,
		      "menu save and reload preserve unified settings");
		const auto old = labels;
		fs::copy_file(zh, "Data/SKSE/Plugins/Threshold_Lang.ini");
		LoadLabels(Config::LangPath);
		for (const auto& [key, value] : old) Check(labels.at(key) != value, "translation gap");
		Write("caption.ini", "[Menu]\nsettings=Nested/Page\n");
		LoadLabels("caption.ini");
		RegisterPage();
		Check(page == "Threshold/设置" && drawPage, "localized section stays one level deep");
		Press("live");
		Press("undo");
		Write("partial.ini", "\xEF\xBB\xBF[Menu]\r\nlive=100% loaded\r\nreload=\r\n");
		const auto backup = labels.at("reload");
		LoadLabels("partial.ini");
		Check(labels.at("reload") == backup && labels.at("live") == "100% loaded", "BOM, safe text, fallback");
		const auto fixture = std::string("\xEF\xBB\xBF[General]\r\nbVerboseLog = 0 ; keep\r\n[PreAttach]\r\n"
			"bAllowCityGates=1\r\n[Other]\r\nCustom=x=y\r\n[PortalM2]\r\nbEnableLiveDoorway=1\r\n"
			"bEnableLiveDoorway = 1#last");
		Write(path,fixture);
		Values all{ false,false,false,false,false,812,2500,1.25f,false,true,true };
		Check(Transfer(path,false,Values{},all)==Result::Waiting,"save all controls");
		const auto bytes=GetBytes(path);
		Check(bytes.starts_with("\xEF\xBB\xBF[General]") && bytes.contains("Custom=x=y\r\n") &&
			bytes.contains("bVerboseLog = 1 ; keep") && bytes.contains("bEnableLiveDoorway = 0#last"),"BOM and comments");
		Values loaded{};
		Check(Transfer(path,true,{},loaded)==Result::Waiting && loaded==all, "all values round-trip");
		Check(Transfer("missing.ini",true,{},loaded)==Result::ReadError && loaded==all,"missing preserves state");
		Write("bad.ini",std::string("x\0y",3));
		Check(Transfer("bad.ini",true,{},loaded)==Result::ReadError, "reject binary");
		auto limited=Values{};
		limited.seconds=-3; limited.exterior=9999; limited.interior=std::numeric_limits<float>::quiet_NaN();
		limited.Clamp();
		Check(limited.seconds==.05f && limited.exterior==4000.f && limited.interior==350.f,"input limits");
		Settings a{}, b{};
		a.verboseLog=a.gpuMotionProbe=false;
		a.roomCullBypass=a.nativeClipMask=a.exteriorLightingSwap=a.autoFallbackClipMask=false;
		b.verboseLog=b.gpuMotionProbe=true;
		b.roomCullBypass=b.nativeClipMask=b.exteriorLightingSwap=b.autoFallbackClipMask=true;
		Config::Publish(a);
		Check(!Config::g_fast.verboseLog.load() && !Config::g_fast.roomCullBypass.load() &&
		      !Config::g_fast.nativeClipMask.load() && !Config::g_fast.exteriorLightingSwap.load() &&
		      !Config::g_fast.autoFallbackClipMask.load(), "fast flags off");
		std::atomic<bool> consistent{true};
		std::thread reader([&]{
			for (int i=0;i<60000;++i) {
				auto c=Config::Get();
				if(c.verboseLog!=c.gpuMotionProbe) consistent=false;
			}
		});
		for (int i=0;i<8000;++i) Config::Publish(i%2 ? a : b);
		reader.join();
		Check(consistent, "torn snapshot");
		Config::Publish(b);
		Check(Config::g_fast.verboseLog.load() && Config::g_fast.roomCullBypass.load() &&
		      Config::g_fast.nativeClipMask.load() && Config::g_fast.exteriorLightingSwap.load() &&
		      Config::g_fast.autoFallbackClipMask.load(), "fast flags on");
		std::cout << "PASS PortalMenu " << checks << " checks including " << labels.size()
		          << " translated labels, disk round-trip, state transitions and concurrent reads\n";
	}
}

int main(int argc, char** argv)
{
	if (argc != 3) return 2;
	try {
		const auto ini = fs::absolute(argv[1]);
		const auto zh = fs::absolute(argv[2]);
		const auto scratch=fs::absolute(argv[0]).parent_path()/("MenuTest-"+std::to_string(GetCurrentProcessId())+"-"+std::to_string(GetTickCount64()));
		if (!fs::create_directory(scratch)) return 3;
		fs::current_path(scratch);
		Portal::Menu::Test(ini,zh);
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "FAIL: " << e.what() << '\n';
		return 1;
	}
}
