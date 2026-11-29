#include "SD/Core/Localization.h"

#include <nlohmann/json.hpp>

#include <Windows.h>

#include <ShlObj.h>
#pragma comment(lib, "Ole32.lib")

#include <algorithm>
#include <chrono>
#include <unordered_map>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>

namespace SD::Localization
{
	namespace
	{
		// Diagnostics go over the debug channel rather than through the spdlog
		// logger: Logging.h is built on SKSE's log alias, and the policy tests
		// link this file deliberately without the settings machinery.
		void Trace(std::string_view a_message)
		{
			const auto needed = ::MultiByteToWideChar(CP_UTF8, 0, a_message.data(),
				static_cast<int>(a_message.size()), nullptr, 0);
			if (needed <= 0) {
				return;
			}
			std::wstring wide(static_cast<std::size_t>(needed), L'\0');
			::MultiByteToWideChar(CP_UTF8, 0, a_message.data(),
				static_cast<int>(a_message.size()), wide.data(), needed);
			wide.push_back(L'\n');
			::OutputDebugStringW(wide.c_str());
		}
		// One loaded dictionary: a flat key -> text map. The menu's strings live in
		// these files, not in literals.
		using Dictionary = std::unordered_map<std::string, std::string>;

		// Where dictionaries live, relative to the game's Data folder. Same folder
		// convention as presets: SKSE/Plugins/SceneDirector/.
		constexpr std::wstring_view kFolder = L"SKSE/Plugins/SceneDirector/Languages";

		// English is the default language and the fallback for every other one.
		constexpr std::string_view kEnglish = "en";

		// Where the choice is remembered, in SD_user.ini. Read and written here
		// rather than through Config, so this file stays dependency-free and the
		// policy tests can link it without the settings machinery.
		constexpr auto kSection = L"Interface";
		constexpr auto kKey = L"sLanguage";

		std::atomic<std::shared_ptr<const Dictionary>>& Active()
		{
			static std::atomic<std::shared_ptr<const Dictionary>> active;
			return active;
		}

		std::atomic<std::shared_ptr<const Dictionary>>& Fallback()
		{
			static std::atomic<std::shared_ptr<const Dictionary>> fallback;
			return fallback;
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

		// Get() hands out raw const char* into dictionary strings, and ImGui keeps
		// reading those until the frame has been drawn. A switch that dropped the
		// previous dictionary would free text the current frame is still pointing
		// at, so every retired dictionary stays alive for the rest of the session.
		// A handful of small maps per switch is nothing.
		void Retire(std::shared_ptr<const void> a_retired)
		{
			static std::vector<std::shared_ptr<const void>> graveyard;
			if (a_retired) {
				std::scoped_lock lock{ GraveyardMutex() };
				graveyard.push_back(std::move(a_retired));
			}
		}

		// The game's root directory, from the running executable, as an absolute
		// wide path. Same approach as Config's GameRoot: relative paths silently
		// read nothing under the profile APIs, and narrowing through the ANSI
		// codepage breaks on install paths it can't represent.
		[[nodiscard]] const std::wstring& GameRoot()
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
			std::wstring folder = GameRoot();
			if (folder.empty()) {
				return {};
			}
			folder += L"\\Data\\";
			folder += kFolder;
			folder += L"\\";
			for (const char c : a_code) {
				folder.push_back(static_cast<wchar_t>(c));
			}
			folder += L".json";
			return folder;
		}

		// Reads one JSON file into a dictionary. Only string values are kept; a
		// malformed file yields an empty map and a warning rather than a crash.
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
						if (entry.value().is_string()) {
							(*dictionary)[entry.key()] = entry.value().get<std::string>();
						}
					}
				}

				return dictionary;
			} catch (const std::exception& a_error) {
				Trace("Language dictionary \"" + std::string{ a_code } + "\" could not be read (" + a_error.what() + "). Its strings fall " "back to English.");
				return std::make_shared<Dictionary>();
			}
		}

		// A language's native name, from its "$name" entry. Files name themselves
		// so the dropdown always shows a language in its own script.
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

		[[nodiscard]] std::string SavedChoice()
		{
			wchar_t value[64]{};
			const auto path = GameRoot() +
				L"\\Data\\SKSE\\Plugins\\SD_user.ini";
			const auto read = ::GetPrivateProfileStringW(kSection, kKey, L"", value,
				static_cast<DWORD>(std::size(value)), path.c_str());
			if (read == 0) {
			return {};  // no explicit choice: Skyrim's language decides
			}
			// Codes are ASCII by convention; narrow explicitly rather than through
			// iterators, which would be a lossy wchar_t -> char conversion.
			std::string code;
			code.reserve(read);
			for (DWORD n = 0; n < read; ++n) {
				code.push_back(static_cast<char>(value[n]));
			}
			return code;
		}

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

		// Wide to ASCII for diagnostics; paths and codes are ASCII in practice, and
		// anything else becomes a placeholder rather than mojibake.
		[[nodiscard]] std::string NarrowDiagnostic(const std::wstring& a_text)
		{
			std::string out;
			out.reserve(a_text.size());
			for (const wchar_t c : a_text) {
				out.push_back(c < 128 ? static_cast<char>(c) : '?');
			}
			return out;
		}

		// The language record: one line, the dictionary code. A file of our own,
		// written atomically with plain file I/O - the Windows profile API used
		// for SD_user.ini can be held in a shadow copy by a mod manager's file
		// system hook, where the write claims success and never reaches the disk.
		[[nodiscard]] std::wstring LanguageRecordPath()
		{
			return GameRoot() + L"\\Data\\SKSE\\Plugins\\SceneDirector\\language.cfg";
		}

		[[nodiscard]] std::string ReadLanguageRecord()
		{
			std::ifstream file{ LanguageRecordPath().c_str(), std::ios::binary };
			std::string code{ std::istreambuf_iterator<char>{file},
				std::istreambuf_iterator<char>{} };
			while (!code.empty() && (code.back() == '\n' || code.back() == '\r' ||
				code.back() == ' ')) {
				code.pop_back();
			}
			return code;
		}

	void SaveChoice(std::string_view a_code)
	{
		// Primary record: our own tiny file, atomic write so a crash can never
		// leave a truncated record.
		std::string problem;
		const auto record = LanguageRecordPath();
		std::error_code ec;
		const std::filesystem::path target(record);
		std::filesystem::create_directories(target.parent_path(), ec);
		std::filesystem::path tmp = target;
		tmp += ".tmp";
		{
			std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
			if (!out) {
				problem = "could not open the language record for writing.";
			} else {
				out << a_code << "\n";
			}
		}
		if (problem.empty()) {
			std::filesystem::rename(tmp, target, ec);
			if (ec) {
				// Rename can fail if the target is locked; overwrite directly.
				std::ofstream out(target, std::ios::binary | std::ios::trunc);
				if (!out) {
					problem = "could not write the language record (rename and "
						"direct overwrite both failed).";
				}
				std::filesystem::remove(tmp, ec);
			}
		}
		if (problem.empty() && ReadLanguageRecord() != std::string{ a_code }) {
			problem = "the language record did not persist (read back \"" +
				ReadLanguageRecord() + "\").";
		}

		// Mirror into SD_user.ini, best effort: tools read it there, and under
		// a mod manager this write can stay in a shadow copy, which is fine
		// now that the record file above is authoritative.
		std::wstring wide;
		for (const char c : a_code) {
			wide.push_back(static_cast<wchar_t>(c));
		}
		const auto path = GameRoot() + L"\\Data\\SKSE\\Plugins\\SD_user.ini";
		if (::WritePrivateProfileStringW(kSection, kKey, wide.c_str(), path.c_str())) {
			::WritePrivateProfileStringW(nullptr, nullptr, nullptr, path.c_str());
		}

		if (problem.empty()) {
			Trace("Interface language choice saved.");
		} else {
			Trace(problem + " Path: " + NarrowDiagnostic(target.wstring()));
		}
		SetSaveProblem(problem);
	}

		// One-time startup: English as the fallback, then the saved choice if its
		// dictionary is present. Nothing is written here; a missing file just falls
		// back to English until the menu writes a valid choice.
		// The Documents record wins (it is the one the menu reliably writes);
		// the ini entry is the fallback for a record written by an older build.
		// The language Skyrim runs in, from the game's ini in Documents ("CHINESE",
		// "ENGLISH"...), folded to a dictionary code. Falls back to "english".
		[[nodiscard]] std::wstring DocumentsFolder()
		{
			wchar_t* documents = nullptr;
			if (FAILED(::SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &documents))) {
				return {};
			}
			std::wstring path = documents;
			::CoTaskMemFree(documents);
			return path;
		}

		[[nodiscard]] std::string SkyrimLanguageCode()
		{
			wchar_t value[64]{};
			const auto ini = GameRoot().empty()
				? std::wstring{}
				: DocumentsFolder() + L"\\My Games\\Skyrim Special Edition\\Skyrim.ini";
			if (ini.empty()) {
				return std::string{ kEnglish };
			}
			const auto read = ::GetPrivateProfileStringW(L"General", L"sLanguage", L"",
				value, static_cast<DWORD>(std::size(value)), ini.c_str());
			std::string code;
			for (DWORD n = 0; n < read; ++n) {
				const wchar_t c = value[n];
				code.push_back(c < 128 ? static_cast<char>(std::tolower(
					static_cast<int>(c))) : static_cast<char>(c));
			}
			if (code == "english") {
				return "en";
			}
			if (code == "chinese") {
				return "zh";
			}
			return code;
		}

		bool Once()
		{
			static const bool once = [] {
				Fallback().store(Load(kEnglish));

				// An explicit choice wins: the menu's record first, then the ini entry.
				// With neither, the menus follow Skyrim's own language when a
				// dictionary for it is installed.
				std::string code = ReadLanguageRecord();
				if (code.empty()) {
					code = SavedChoice();
				}
				if (code.empty()) {
					code = SkyrimLanguageCode();
				}
				if (code != kEnglish) {
					const auto dictionary = Load(code);
					if (dictionary && !dictionary->empty()) {
						Active().store(dictionary);
						ActiveCode().store(std::make_shared<const std::string>(code));
					} else {
						Trace("[Interface] sLanguage=" + code +
							  " has no dictionary in Data/SKSE/Plugins/SceneDirector/Languages; using English.");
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
		// often, the way the presets page re-reads its folder.
		constexpr auto kTtl = std::chrono::seconds(2);

		static std::mutex                                         mutex;
		static std::vector<std::pair<std::string, std::string>>   cache;
		static std::chrono::steady_clock::time_point              taken{};

		std::scoped_lock lock{ mutex };
		const auto       now = std::chrono::steady_clock::now();
		if (!cache.empty() && now - taken < kTtl) {
			return cache;
		}

		const auto folder = GameRoot().empty()
			? std::wstring{}
			: GameRoot() + L"\\Data\\" + std::wstring{ kFolder };

		std::vector<std::pair<std::string, std::string>> choices;
		std::error_code                                  ec;
		for (const auto& entry : std::filesystem::directory_iterator{ folder, ec }) {
			if (entry.path().extension() != L".json") {
				continue;
			}
			// Codes are ASCII by convention, so narrowing one never mangles it.
			const auto code = entry.path().stem().string();
			choices.push_back({ code, NativeName(code) });
		}

		if (ec) {
			return cache;  // no folder: keep whatever was listed before
		}

		std::ranges::sort(choices,
			[](const auto& a_left, const auto& a_right) {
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

		// The same choice again needs no work, but it still records itself, so a
		// hand-edited SD_user.ini settles back to what the menu last showed.
		if (a_code == Current()) {
			SaveChoice(a_code);
			return true;
		}

		const auto dictionary = Load(a_code);
		if (!dictionary || dictionary->empty()) {
			Trace("No dictionary for "" + std::string{ a_code } + "" in Data/SKSE/Plugins/SceneDirector/Languages; keeping " + std::string{ Current() } + ".");
			return false;
		}

		Retire(Active().exchange(dictionary));
		Retire(ActiveCode().exchange(std::make_shared<const std::string>(a_code)));

		SaveChoice(a_code);

		Trace("Interface language set to \"" + std::string{ a_code } + "\" (" + std::to_string(dictionary->size()) + " strings).");
		return true;
	}

	const char* Get(std::string_view a_key)
	{
		return Get(a_key, a_key);
	}

	const char* Get(std::string_view a_key, std::string_view a_fallback)
	{
		static_cast<void>(Once());

		// The active dictionary first, then English, then whatever the caller
		// supplied for keys this build composed at runtime.
		if (const auto active = Active().load()) {
			if (const auto found = active->find(std::string{ a_key });
				found != active->end()) {
				return found->second.c_str();
			}
		}

		if (const auto english = Fallback().load()) {
			if (const auto found = english->find(std::string{ a_key });
				found != english->end()) {
				return found->second.c_str();
			}
		}

		return a_fallback.data();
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

			// {0}..{9}. Anything else -- a lone brace, a two-digit index, an out-of-
			// range one -- is kept as written, so a typo reads as the pattern rather
			// than as a hole.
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

	// Diagnostics for the last language-save attempt: nullptr when the choice
	// persisted, otherwise a one-line explanation for the About page.
	const char* LastSaveProblem()
	{
		static thread_local std::string snapshot;
		std::scoped_lock lock{ SaveProblemMutex() };
		snapshot = SaveProblemSlot();
		return snapshot.empty() ? nullptr : snapshot.c_str();
	}
}
