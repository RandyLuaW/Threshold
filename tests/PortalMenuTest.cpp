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
		Check(active.dialWeatherPreview && !active.traceDoorWeather, "weather preview without tracing");
		Check(active.riverwoodFrame && !active.innGrounding && !active.traceInnGrounding &&
		      active.stepInnFrontPreview && active.fullRoomPhysics, "release step options without manual positioning or grounding trace");
		Check(!active.stepInnStreetPreview && active.keepInnExitManager &&
		      !active.traceInnDoor && active.skipVerticalDoors, "release street preview off, exit manager and vertical door fallback on, trace off");
		{
			Config::Settings oldIni{};
			std::istringstream noKeys("[General]\nbEnabled=1\n");
			Check(Config::Parse(noKeys, oldIni) && !oldIni.riverwoodFrame && !oldIni.innGrounding && !oldIni.traceInnGrounding &&
			      !oldIni.stepInnFrontPreview && !oldIni.fullRoomPhysics && !oldIni.stepInnStreetPreview &&
			      !oldIni.keepInnExitManager && !oldIni.traceInnDoor && !oldIni.skipVerticalDoors, "legacy ini opts out");
			Config::Settings split{};
			Config::Settings both{};
			std::istringstream dual("[General]\nbInnGrounding=1\n[PreAttach]\nbStepInnFrontPreview=1\nbFullRoomPhysics=1\n");
			Check(Config::Parse(dual, both) && !both.innGrounding && both.stepInnFrontPreview &&
			      !both.traceInnGrounding && both.fullRoomPhysics, "no actor writes when room stepping, trace independent");
			Config::Settings invalid{};
			std::istringstream bad("[PreAttach]\nbFullRoomPhysics=1\nbStepInnFrontPreview=invalid\n");
			Check(Config::Parse(bad, invalid) && !invalid.stepInnFrontPreview && !invalid.fullRoomPhysics, "no orphan override");
			Config::Settings invalidNew{};
			std::istringstream badNew("[PreAttach]\nbStepInnStreetPreview=invalid\nbKeepInnExitManager=maybe\nbTraceInnDoor=2\nbSkipVerticalDoors=nope\n");
			Check(Config::Parse(badNew, invalidNew) && !invalidNew.stepInnStreetPreview && !invalidNew.keepInnExitManager &&
			      !invalidNew.traceInnDoor && !invalidNew.skipVerticalDoors, "invalid door-policy keys fail closed");
			Config::Settings streetOnly{};
			std::istringstream streetDual("[General]\nbInnGrounding=1\n[PreAttach]\nbBanneredMareHostExit=0\nbStepInnStreetPreview=1\nbFullRoomPhysics=1\n");
			Check(Config::Parse(streetDual, streetOnly) && streetOnly.stepInnStreetPreview && !streetOnly.innGrounding &&
			      !streetOnly.stepInnFrontPreview && !streetOnly.fullRoomPhysics, "street stepping disables manual grounding without enabling full room physics");
			Config::Settings hostExitStreet{};
			std::istringstream blockedStreet("[General]\nbInnGrounding=1\n[PreAttach]\nbBanneredMareHostExit=1\nbStepInnStreetPreview=1\n");
			Check(Config::Parse(blockedStreet, hostExitStreet) && hostExitStreet.banneredMareHostExit &&
			      !hostExitStreet.stepInnStreetPreview && hostExitStreet.innGrounding, "host exit disables street stepping");
			std::istringstream partial("[General]\nbTraceFrameClip=0\nbRiverwoodFrame=1\nbInnGrounding=invalid\nbTraceInnGrounding=1\n");
			Check(Config::Parse(partial, split) && split.riverwoodFrame && !split.traceFrameClip && !split.innGrounding && split.traceInnGrounding, "independent diagnostics and fail closed");
		}
		Check(!active.traceFrameClip, "frame comparison disabled in release INI");
		Check(active.banneredMareHostExit && active.keepInnDoorManager && active.skipArcadiaWithAssetDoctor &&
			!active.requestedExteriorStep && !active.stepExteriorHavok, "packaged Whiterun safety settings and legacy global exterior step off");
		{
			Config::Settings defaults{}, old{};
			std::istringstream missing("[PreAttach]\nbIntentPreAttach=1\n");
			Check(Config::Parse(missing, defaults) && !defaults.traceFrameClip && defaults.banneredMareHostExit && !defaults.keepInnDoorManager &&
				defaults.skipArcadiaWithAssetDoctor, "missing keys keep host exit and preserve normal freeze");
			std::istringstream overrides("[PreAttach]\nbKeepInnDoorManager=0\nbBanneredMareHostExit=0\n"
				"bSkipArcadiaWithAssetDoctor=0\n[PortalM2]\nbStepExteriorHavok=1\n");
			old.keepInnDoorManager = true;
			Check(Config::Parse(overrides, old) && !old.keepInnDoorManager && !old.banneredMareHostExit &&
				!old.skipArcadiaWithAssetDoctor && old.requestedExteriorStep && !old.stepExteriorHavok,
				"independent controls and inert legacy exterior step");
		}
		Check(active.openShaders227, "2.27 profile requested by R32");
		{
			Config::Settings prior{};
			std::istringstream old("[General]\nbDialWeatherPreview=1\n");
			Check(Config::Parse(old, prior) && !prior.openShaders227, "R31 config does not opt in");
			auto opt = active;
			std::istringstream disabled("[General]\nbOpenShaders227=0\nbDialWeatherPreview=1\n");
			Check(Config::Parse(disabled, opt) && !opt.openShaders227 && opt.dialWeatherPreview, "independent rollback");
		}
		{
			Config::Settings prior{};
			std::istringstream before("[General]\nbVerboseLog=0\n");
			Check(Config::Parse(before, prior) && !prior.dialWeatherPreview && !prior.traceDoorWeather,
				"older INI preserves R30");
			auto opt = active;
			std::istringstream traceOnly("[General]\nbDialWeatherPreview=0\nbTraceDoorWeather=1\n");
			Check(Config::Parse(traceOnly, opt) && !opt.dialWeatherPreview && opt.traceDoorWeather,
				"trace without changing the preview");
			std::istringstream previewOnly("[General]\nbDialWeatherPreview=1\nbTraceDoorWeather=0\n");
			Check(Config::Parse(previewOnly, opt) && opt.dialWeatherPreview && !opt.traceDoorWeather,
				"preview without tracing");
		}
	Check(active.interiorActorAperture, "R30 test INI enables the aperture test");
	{
		std::istringstream v29("[PortalM2]\nbInteriorActorPreviewCull=1\n");
		Config::Settings previous{};
		Check(Config::Parse(v29, previous) && previous.interiorActorPreviewCull && !previous.interiorActorAperture,
			"R29 INI does not enable code 5");
		std::istringstream rollback("[PortalM2]\nbInteriorActorPreviewCull=1\nbInteriorActorAperture=0\n");
		Config::Settings explicitOff{};
		explicitOff.interiorActorAperture = true;
		Check(Config::Parse(rollback, explicitOff) && explicitOff.interiorActorPreviewCull && !explicitOff.interiorActorAperture,
			"aperture trial can be disabled independently");
	}
	Check(active.interiorActorPreviewCull && active.showMergedActors && active.nativeClipMask, "R29 package requests actor culling");
	{
		std::istringstream previous("[PortalM2]\nbShowMergedActors=1\n");
		Config::Settings old{};
		Check(Config::Parse(previous, old) && !old.interiorActorPreviewCull, "older files preserve R28 actor behavior");
		std::istringstream disabled("[PortalM2]\nbInteriorActorPreviewCull=0\n");
		Config::Settings settings{};
		settings.interiorActorPreviewCull = true;
		Check(Config::Parse(disabled, settings) && !settings.interiorActorPreviewCull, "independent visibility opt-out");
	}
	Check(!active.traceInteriorActors && !active.verboseLog && !active.gpuMotionProbe, "quiet defaults");
	{
		Config::Settings old{};
		std::istringstream previous("[General]\nbVerboseLog=0\nbGpuMotionProbe=0\n");
		Check(Config::Parse(previous, old) && !old.traceInteriorActors, "tracing requires explicit opt-in");
		std::istringstream trace("[General]\nbTraceInteriorActors=1\n");
		Check(Config::Parse(trace, old) && old.traceInteriorActors, "actor diagnostic opt-in");
		Config::Settings optOut{};
		std::istringstream disabled("[General]\nbTraceInteriorActors=0\nbVerboseLog=1\n");
		Check(Config::Parse(disabled, optOut) && !optOut.traceInteriorActors && optOut.verboseLog,
			"actor trace can be disabled without muting detailed logs");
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
		Check(Config::Get().openShaders227 && Config::Get().dialWeatherPreview && !Config::Get().traceDoorWeather, "menu reload preserves weather and lighting");
		Check(Config::Get().riverwoodFrame && !Config::Get().innGrounding && !Config::Get().traceInnGrounding &&
		      Config::Get().stepInnFrontPreview && Config::Get().fullRoomPhysics, "menu preserves advanced options");
		Check(!Config::Get().stepInnStreetPreview && Config::Get().keepInnExitManager &&
		      !Config::Get().traceInnDoor && Config::Get().skipVerticalDoors, "menu save and reload preserve door-policy keys");
		Check(!Config::Get().traceFrameClip && Config::Get().banneredMareHostExit && Config::Get().keepInnDoorManager &&
			Config::Get().skipArcadiaWithAssetDoctor && !Config::Get().traceInteriorActors &&
			Config::Get().interiorActorPreviewCull && Config::Get().interiorActorAperture,
			"save and reload preserve routing and visibility with tracing off");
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
		b.verboseLog=b.gpuMotionProbe=true;
		Config::Publish(a);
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
