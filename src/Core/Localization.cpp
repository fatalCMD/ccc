#include "SD/Core/Localization.h"

#include <Windows.h>
#include <ShlObj.h>

#pragma comment(lib, "Ole32.lib")

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>

namespace SD::Localization
{
	namespace
	{
		// One loaded dictionary: English source string -> translation. The menu's
		// text lives in these files, not in literals; a missing or empty line
		// falls back to the English source itself.
		// Diagnostics go to the debug channel rather than through the logger:
		// Logging.h is built on SKSE headers, and the policy tests link this
		// module without them.
		void Trace(const std::string& a_message)
		{
			const auto needed = ::MultiByteToWideChar(CP_UTF8, 0, a_message.c_str(),
				static_cast<int>(a_message.size()), nullptr, 0);
			if (needed <= 0) {
				return;
			}
			std::wstring wide(static_cast<std::size_t>(needed), L' ');
			::MultiByteToWideChar(CP_UTF8, 0, a_message.c_str(),
				static_cast<int>(a_message.size()), wide.data(), needed);
			wide.push_back(L' ');
			::OutputDebugStringW(wide.c_str());
		}

		using Dictionary = std::unordered_map<std::string, std::string>;

		// Where dictionaries live, relative to the game's Data folder.
		constexpr std::wstring_view kFolder = L"SKSE/Plugins/SceneDirector/Languages";

		// English is the source language: its strings are the keys, so it needs
		// no dictionary file.
		constexpr std::string_view kEnglish = "en";

		constexpr auto kSection = L"Interface";
		constexpr auto kKey = L"sLanguage";

		// Atomic shared pointers: the render thread reads while a language
		// switch replaces the whole dictionary. Reading never takes a lock, and
		// switching never mutates what a reader already holds.
		std::atomic<std::shared_ptr<const Dictionary>>& Active()
		{
			static std::atomic<std::shared_ptr<const Dictionary>> active;
			return active;
		}

		std::atomic<std::shared_ptr<const std::string>>& ActiveCode()
		{
			static std::atomic<std::shared_ptr<const std::string>> code;
			return code;
		}

		std::mutex& GraveyardMutex()
		{
			static std::mutex mutex;
			return mutex;
		}

		// Tr() hands out raw const char* into dictionary strings, and ImGui
		// keeps reading those until the frame has been drawn. A switch that
		// dropped the previous dictionary would free text the current frame is
		// still pointing at, so every retired dictionary stays alive for the
		// rest of the session. A handful of small maps per switch is nothing.
		void Retire(std::shared_ptr<const void> a_retired)
		{
			static std::vector<std::shared_ptr<const void>> graveyard;
			if (a_retired) {
				std::scoped_lock lock{ GraveyardMutex() };
				graveyard.push_back(std::move(a_retired));
			}
		}

		// The game's root directory, from the running executable, as an absolute
		// wide path. Relative paths silently read nothing under the profile
		// APIs and break under install paths the ANSI codepage can't represent.
		[[nodiscard]] std::wstring GameRoot()
		{
			static const std::wstring root = [] {
				std::vector<wchar_t> buffer(MAX_PATH);
				for (;;) {
					const auto length = ::GetModuleFileNameW(nullptr, buffer.data(),
						static_cast<DWORD>(buffer.size()));
					if (length == 0) {
						return std::wstring{};
					}
					if (length < buffer.size()) {
						return std::filesystem::path{ buffer.data() }.parent_path().wstring();
					}
					if (buffer.size() >= 32768) {
						return std::wstring{};
					}
					buffer.resize(buffer.size() * 2);
				}
			}();
			return root;
		}

		[[nodiscard]] std::wstring DictionaryPath(std::string_view a_code)
		{
			std::wstring path = GameRoot();
			if (path.empty()) {
				return {};
			}
			path += L"\\Data\\";
			path += kFolder;
			path += L"\\";
			for (const char c : a_code) {
				path.push_back(static_cast<wchar_t>(c));
			}
			path += L".json";
			return path;
		}

		// Reads one JSON file into a dictionary. Empty translations are skipped
		// (they mean "show the English source"); a malformed file yields an
		// empty map and a warning rather than a crash.
		[[nodiscard]] std::shared_ptr<const Dictionary> Load(std::string_view a_code)
		{
			const auto path = DictionaryPath(a_code);

			std::ifstream file{ path.c_str(), std::ios::binary };
			if (!file.is_open()) {
				return nullptr;
			}

			try {
				const auto json = nlohmann::json::parse(file);

				auto dictionary = std::make_shared<Dictionary>();
				if (json.is_object()) {
					dictionary->reserve(json.size());
					for (auto entry = json.begin(); entry != json.end(); ++entry) {
						if (entry.value().is_string() && !entry.value().get<std::string>().empty()) {
							(*dictionary)[entry.key()] = entry.value().get<std::string>();
						}
					}
				}

				return dictionary;
			} catch (const std::exception& a_error) {
				Trace("Language dictionary \"" + std::string{ a_code } + "\" could not be read (" +
					a_error.what() + "). Its strings fall back to English.");
				return std::make_shared<Dictionary>();
			}
		}

		// A language's native name, from its "$name" entry. Files name
		// themselves so the dropdown always shows a language in its own script.
		[[nodiscard]] std::string NativeName(std::string_view a_code)
		{
			const auto dictionary = Load(a_code);
			if (dictionary) {
				if (const auto found = dictionary->find("$name");
					found != dictionary->end()) {
					return found->second;
				}
			}
			return std::string{ a_code };
		}

		// The language record: one line, the dictionary code. A file of our own,
		// written atomically with plain file I/O - the Windows profile API used
		// for SD_user.ini can be held in a shadow copy by a mod manager's file
		// system hook, where the write claims success and never reaches the disk.
		[[nodiscard]] std::wstring RecordPath()
		{
			std::wstring path = GameRoot();
			if (path.empty()) {
				return {};
			}
			path += L"\\Data\\SKSE\\Plugins\\SceneDirector\\language.cfg";
			return path;
		}

		[[nodiscard]] std::string ReadRecord()
		{
			const auto path = RecordPath();
			if (path.empty()) {
				return {};
			}
			std::ifstream file{ path.c_str(), std::ios::binary };
			std::string code{ std::istreambuf_iterator<char>{file},
				std::istreambuf_iterator<char>{} };
			while (!code.empty() && (code.back() == '\n' || code.back() == '\r' ||
				code.back() == ' ')) {
				code.pop_back();
			}
			return code;
		}

		void SaveRecord(std::string_view a_code)
		{
			const auto path = RecordPath();
			if (path.empty()) {
				return;
			}

			// Atomic write: emit to a sibling temp file, then rename over the
			// target, so a crash mid-write can never leave a truncated record.
			std::error_code ec;
			const std::filesystem::path target(path);
			std::filesystem::create_directories(target.parent_path(), ec);
			std::filesystem::path tmp = target;
			tmp += ".tmp";
			{
				std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
				if (!out) {
					Trace("Could not open the language record for writing.");
					return;
				}
				out << a_code << "\n";
			}
			std::filesystem::rename(tmp, target, ec);
			if (ec) {
				// Rename can fail if the target is locked; overwrite directly.
				std::ofstream out(target, std::ios::binary | std::ios::trunc);
				if (!out) {
					Trace("Could not write the language record (rename and direct "
						"overwrite both failed).");
					return;
				}
				out << a_code << "\n";
				std::filesystem::remove(tmp, ec);
			}
		}

		// The choice mirrored in SD_user.ini by older builds or tools. Absent
		// key yields "".
		[[nodiscard]] std::string SavedChoice()
		{
			wchar_t value[64]{};
			const auto path = GameRoot().empty()
				? std::wstring{}
				: GameRoot() + L"\\Data\\SKSE\\Plugins\\SD_user.ini";
			if (path.empty()) {
				return {};
			}
			const auto read = ::GetPrivateProfileStringW(kSection, kKey, L"", value,
				static_cast<DWORD>(std::size(value)), path.c_str());
			std::string code;
			code.reserve(read);
			for (DWORD n = 0; n < read; ++n) {
				code.push_back(static_cast<char>(value[n]));
			}
			return code;
		}

		void MirrorChoice(std::string_view a_code)
		{
			const auto path = GameRoot().empty()
				? std::wstring{}
				: GameRoot() + L"\\Data\\SKSE\\Plugins\\SD_user.ini";
			if (path.empty()) {
				return;
			}
			std::wstring wide;
			for (const char c : a_code) {
				wide.push_back(static_cast<wchar_t>(c));
			}
			if (!::WritePrivateProfileStringW(kSection, kKey, wide.c_str(), path.c_str())) {
				Trace("Could not write [Interface] sLanguage to SD_user.ini (error " +
					std::to_string(::GetLastError()) + ").");
				return;
			}
			::WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
		}

		// The language Skyrim runs in, from the game's ini in Documents
		// ("CHINESE", "ENGLISH"...), folded to a dictionary code.
		[[nodiscard]] std::string SkyrimLanguage()
		{
			wchar_t value[64]{};
			wchar_t* documents = nullptr;
			if (FAILED(::SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents))) {
				return std::string{ kEnglish };
			}
			std::wstring ini = documents;
			::CoTaskMemFree(documents);
			ini += L"\\My Games\\Skyrim Special Edition\\Skyrim.ini";

			const auto read = ::GetPrivateProfileStringW(L"General", L"sLanguage", L"",
				value, static_cast<DWORD>(std::size(value)), ini.c_str());
			std::string name;
			for (DWORD n = 0; n < read; ++n) {
				const wchar_t c = value[n];
				name.push_back(c < 128 ? static_cast<char>(std::tolower(
					static_cast<int>(c))) : static_cast<char>(c));
			}
			if (name == "english") {
				return "en";
			}
			if (name == "chinese") {
				return "zh";
			}
			return name.empty() ? std::string{ kEnglish } : name;
		}

		// Diagnostics for the last language-save attempt: empty when the choice
		// persisted, otherwise a one-line explanation (shown on the About page).
		std::mutex& SaveProblemMutex()
		{
			static std::mutex mutex;
			return mutex;
		}

		std::string& SaveProblemSlot()
		{
			static std::string problem;
			return problem;
		}

		void SetSaveProblem(std::string_view a_problem)
		{
			std::scoped_lock lock{ SaveProblemMutex() };
			SaveProblemSlot() = std::string{ a_problem };
		}

		// Startup, in order: English fallback; then the saved choice - our own
		// record file first, then the SD_user.ini mirror written by older
		// builds - then the language Skyrim itself runs in when a dictionary
		// for it is installed. Nothing writes here; only an explicit choice in
		// the menu persists.
		bool Once()
		{
			static const bool once = [] {
				std::string code = ReadRecord();
				if (code.empty()) {
					code = SavedChoice();
				}
				if (code.empty() || code == kEnglish) {
					code = SkyrimLanguage();
				}
				if (code != kEnglish) {
					const auto dictionary = Load(code);
					if (dictionary && !dictionary->empty()) {
						Active().store(std::move(dictionary));
						ActiveCode().store(std::make_shared<const std::string>(code));
					} else {
						Trace("No dictionary for \"" + code +
							"\"; the menus stay in English.");
					}
				}
				return true;
			}();
			return once;
		}
	}

	void Initialize()
	{
		static_cast<void>(Once());
	}

	std::vector<std::pair<std::string, std::string>> Choices()
	{
		static_cast<void>(Once());

		// Drawn per frame, but the folder rarely changes; re-scan at most this
		// often rather than every frame.
		constexpr auto kTtl = std::chrono::seconds(2);

		static std::mutex mutex;
		static std::vector<std::pair<std::string, std::string>> cache;
		static std::chrono::steady_clock::time_point taken{};

		std::scoped_lock lock{ mutex };
		const auto       now = std::chrono::steady_clock::now();
		if (!cache.empty() && now - taken < kTtl) {
			return cache;
		}

		std::vector<std::pair<std::string, std::string>> choices;
		std::error_code                                  ec;
		for (const auto& entry : std::filesystem::directory_iterator(
			GameRoot().empty()
				? std::wstring{}
				: GameRoot() + L"\\Data\\" + std::wstring{ kFolder }, ec)) {
			if (entry.path().extension() != L".json") {
				continue;
			}
			// Codes are ASCII by convention, so narrowing one never mangles it.
			const auto code = entry.path().stem().string();
			// English.json is the translator template, not a language.
			if (code == "English") {
				continue;
			}
			choices.push_back({ code, NativeName(code) });
		}
		if (ec) {
			return {};
		}

		std::ranges::sort(choices, [](const auto& a_left, const auto& a_right) {
			return a_left.second < a_right.second;
		});

		taken = now;
		cache = choices;
		return choices;
	}

	std::string_view Current()
	{
		static_cast<void>(Once());
		if (const auto code = ActiveCode().load()) {
			return *code;
		}
		return kEnglish;
	}

	bool Set(std::string_view a_code)
	{
		static_cast<void>(Once());

		if (a_code.empty()) {
			return false;
		}

		// The same choice again needs no work, but it still records itself, so
		// a hand-edited record settles back to what the menu last showed.
		if (a_code == Current()) {
			SaveRecord(a_code);
			MirrorChoice(a_code);
			return true;
		}

		// English is the source language: it needs no file, so switching to it
		// just clears the overlay.
		if (a_code == kEnglish) {
			Retire(Active().exchange(std::make_shared<const Dictionary>()));
			ActiveCode().store(std::make_shared<const std::string>(a_code));
			SaveRecord(a_code);
			MirrorChoice(a_code);
			return true;
		}

		const auto dictionary = Load(a_code);
		if (!dictionary || dictionary->empty()) {
			Trace("No dictionary for \"" + std::string{ a_code } +
				"\"; keeping " + std::string{ Current() } + ".");
			return false;
		}

		Retire(Active().exchange(dictionary));
		Retire(ActiveCode().exchange(std::make_shared<const std::string>(a_code)));

		SaveRecord(a_code);
		MirrorChoice(a_code);

		Trace("Interface language set to \"" + std::string{ a_code } + "\" (" +
			std::to_string(dictionary->size()) + " strings).");
		return true;
	}

	const char* Tr(std::string_view a_source)
	{
		static_cast<void>(Once());
		if (const auto active = Active().load()) {
			if (const auto found = active->find(std::string{ a_source });
				found != active->end() && !found->second.empty()) {
				return found->second.c_str();
			}
		}
		return a_source.data();
	}

	std::string ReplacePlaceholders(
		std::string_view a_pattern, const std::vector<std::string>& a_args)
	{
		std::string out;
		out.reserve(a_pattern.size());

		for (std::size_t i = 0; i < a_pattern.size(); ++i) {
			if (a_pattern[i] != '{') {
				out.push_back(a_pattern[i]);
				continue;
			}

			// {0}..{9}. Anything else - a lone brace, a two-digit index, an
			// out-of-range one - is kept as written, so a typo reads as the
			// pattern rather than as a hole.
			const auto close = a_pattern.find('}', i + 1);
			if (close == i + 2 && a_pattern[i + 1] >= '0' && a_pattern[i + 1] <= '9') {
				const auto index = static_cast<std::size_t>(a_pattern[i + 1] - '0');
				if (index < a_args.size()) {
					out += a_args[index];
					i = close;
					continue;
				}
			}

			out.push_back(a_pattern[i]);
		}
		return out;
	}

	const char* LastSaveProblem()
	{
		std::scoped_lock lock{ SaveProblemMutex() };
		static thread_local std::string snapshot;
		snapshot = SaveProblemSlot();
		return snapshot.empty() ? nullptr : snapshot.c_str();
	}
}
