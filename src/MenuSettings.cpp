#include "MenuSettings.h"

#include <Windows.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cctype>
#include <fstream>
#include <sstream>
#include <vector>

namespace Portal::Menu
{
	Values Values::Read(const Settings& s)
	{
		return { s.enableLiveDoorway, s.allowCityGates, s.allowExteriorToInterior,
			s.allowInteriorToExterior, s.allowInteriorToInterior, s.preAttachDistance,
			s.exteriorPreAttachDistance, s.doorOpenDurationSec, s.skipAutosave, s.verboseLog, s.gpuMotionProbe };
	}

	void Values::Clamp()
	{
		auto limit = [](float& v, float low, float high, float fallback) {
			v = std::isfinite(v) ? std::clamp(v, low, high) : fallback;
		};
		limit(interior, 64, 1200, 350);
		limit(exterior, 128, 4000, 1200);
		limit(seconds, .05f, 3.f, .35f);
	}

	void Values::Apply(Settings& s) const
	{
		s.enableLiveDoorway = live;
		s.allowCityGates = gates;
		s.allowExteriorToInterior = enter;
		s.allowInteriorToExterior = exit;
		s.allowInteriorToInterior = inside;
		s.preAttachDistance = interior;
		s.exteriorPreAttachDistance = exterior;
		s.doorOpenDurationSec = seconds;
		s.skipAutosave = skipAutosave;
		s.verboseLog = verbose;
		s.gpuMotionProbe = gpu;
	}

	void State::Sync(const Settings& s)
	{
		active = s;
		baseDetach = s.requestedDetach;
		baseExteriorDetach = s.requestedExteriorDetach;
		disk = draft = Values::Read(s);
		result = Result::None;
		status = {};
	}

	bool State::ApplyIfIdle()
	{
		if (!status.Idle() || result != Result::Waiting) return false;
		disk.Apply(active);
		active.detachDistance = std::max(baseDetach, active.preAttachDistance + 80.f);
		active.exteriorDetachDistance = std::max(baseExteriorDetach, active.exteriorPreAttachDistance + 200.f);
		result = reload ? Result::Reloaded : Result::Applied;
		return true;
	}

	namespace
	{
		std::string_view Trim(std::string_view s)
		{
			const auto begin = s.find_first_not_of(" \t\r\n");
			if (begin == s.npos) return {};
			return s.substr(begin, s.find_last_not_of(" \t\r\n") - begin + 1);
		}

		bool Equal(std::string_view a, std::string_view b)
		{
			return std::ranges::equal(a, b, [](unsigned char l, unsigned char r) { return std::tolower(l) == std::tolower(r); });
		}

		struct Change
		{
			std::string_view section, key;
			std::string value;
			bool found{};
		};

		std::string Number(float x)
		{
			char buf[48]{};
			const auto end = std::to_chars(buf, buf + sizeof(buf), x);
			return { buf, end.ptr };
		}

		// Rewrite just the values of edited keys. Preserve BOM, layout, inline
		// comments, duplicate keys, custom sections and all advanced settings.
		std::string Edit(const std::string& data, const Values& before, const Values& v)
		{
			std::vector<Change> changes;
			auto flag = [&](const char* sec, const char* name, bool was, bool now) {
				if (now != was) changes.push_back({ sec, name, now ? "1" : "0" });
			};
			auto slider = [&](const char* sec, const char* name, float was, float now) {
				if (now != was) changes.push_back({ sec, name, Number(now) });
			};
			flag("General", "bVerboseLog", before.verbose, v.verbose);
			flag("General", "bGpuMotionProbe", before.gpu, v.gpu);
			flag("PreAttach", "bAllowCityGates", before.gates, v.gates);
			flag("PreAttach", "bAllowExteriorToInterior", before.enter, v.enter);
			flag("PreAttach", "bAllowInteriorToExterior", before.exit, v.exit);
			flag("PreAttach", "bAllowInteriorToInterior", before.inside, v.inside);
			slider("PreAttach", "fPreAttachDistance", before.interior, v.interior);
			slider("PreAttach", "fExteriorPreAttachDistance", before.exterior, v.exterior);
			flag("Travel", "bSkipAutosave", before.skipAutosave, v.skipAutosave);
			flag("PortalM2", "bEnableLiveDoorway", before.live, v.live);
			slider("PortalM2", "fDoorOpenDurationSec", before.seconds, v.seconds);

			const std::string_view raw(data);
			std::string_view section;
			std::size_t pos = raw.starts_with("\xEF\xBB\xBF") ? 3 : 0;
			std::string out(data, 0, pos);
			const std::string nl = data.contains("\r\n") ? "\r\n" : "\n";
			while (pos < raw.size()) {
				auto end = raw.find('\n', pos);
				end = end == raw.npos ? raw.size() : end + 1;
				const auto line = raw.substr(pos, end - pos);
				const auto code = Trim(line.substr(0, line.find_first_of(";#")));
				if (code.starts_with('[') && code.ends_with(']')) {
					section = Trim(code.substr(1, code.size() - 2));
				} else if (const auto eq = code.find('='); eq != code.npos) {
					for (auto& c : changes) {
						if (!Equal(section, c.section) || !Equal(Trim(code.substr(0, eq)), c.key)) continue;
						const auto value = Trim(code.substr(eq + 1));
						const auto offset = static_cast<std::size_t>((value.empty() ? code.data() + eq + 1 : value.data()) - raw.data());
						out.append(raw.substr(pos, offset - pos));
						out += c.value;
						pos = offset + value.size();
						c.found = true;
						break;
					}
				}
				out.append(raw.substr(pos, end - pos));
				pos = end;
			}
			// Insert missing keys into an existing section, including files with no final newline.
			for (const auto& c : changes) {
				if (c.found) continue;
				std::size_t start = out.starts_with("\xEF\xBB\xBF") ? 3 : 0;
				bool inserted = false;
				while (start < out.size()) {
					const auto end = out.find('\n', start);
					auto line = std::string_view(out).substr(start, end - start);
					line = Trim(line.substr(0, line.find_first_of(";#")));
					if (line.starts_with('[') && line.ends_with(']') && Equal(Trim(line.substr(1, line.size() - 2)), c.section)) {
						if (end == out.npos) out += nl;
						out.insert(end == out.npos ? out.size() : end + 1, std::string(c.key) + "=" + c.value + nl);
						inserted = true;
						break;
					}
					if (end == out.npos) break;
					start = end + 1;
				}
				if (!inserted) out += nl + "[" + std::string(c.section) + "]" + nl + std::string(c.key) + "=" + c.value + nl;
			}
			return out;
		}

		bool Read(const std::filesystem::path& path, std::string& data)
		{
			std::ifstream in(path, std::ios::binary | std::ios::ate);
			if (!in || in.tellg() <= 0 || in.tellg() > 1024 * 1024) return false;
			data.resize(static_cast<std::size_t>(in.tellg()));
			in.seekg(0);
			return static_cast<bool>(in.read(data.data(), static_cast<std::streamsize>(data.size()))) &&
			       data.find('\0') == data.npos;
		}

		bool Replace(const std::filesystem::path& path, const std::string& old, const std::string& data)
		{
			const auto tmp = path.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId());
			const auto backup = path.wstring() + L".bak";
			HANDLE file = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
			if (file == INVALID_HANDLE_VALUE) return false;
			DWORD n{};
			const bool written = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &n, nullptr) &&
			                     n == data.size() && FlushFileBuffers(file);
			CloseHandle(file);
			std::string check;
			if (written && Read(tmp, check) && check == data && Read(path, check) && check == old &&
			    CopyFileW(path.c_str(), backup.c_str(), FALSE) && Read(backup, check) && check == old &&
			    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				return Read(path, check) && check == data;
			}
			DeleteFileW(tmp.c_str());
			return false;
		}
	}

	Result Transfer(const std::filesystem::path& path, bool reload, const Values& expected, Values& requested)
	{
		std::string input;
		if (!Read(path, input)) return Result::ReadError;
		Settings source;
		std::istringstream in(input);
		if (!Config::Parse(in, source)) return Result::ReadError;
		if (reload) {
			requested = Values::Read(source);
		} else {
			if (Values::Read(source) != expected) return Result::Conflict;
			requested.Clamp();
			const auto data = Edit(input, expected, requested);
			Settings parsed;
			std::istringstream edited(data);
			if (!Config::Parse(edited, parsed) || Values::Read(parsed) != requested) return Result::WriteError;
			if (data != input && !Replace(path, input, data)) return Result::WriteError;
		}
		return Result::Waiting;
	}
}
