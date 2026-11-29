#pragma once

// External UI dictionaries.
//
// Everything the settings menu draws comes from a JSON file under
// Data/SKSE/Plugins/SceneDirector/Languages/<code>.json rather than from string
// literals in this DLL. Text changes then only touch a dictionary: a
// translation can be fixed, extended or added (a new language is just another
// file) with no rebuild. en.json ships with the mod and is the default; every
// other file is keyed against it, so a key missing from a translation falls
// back to English rather than to nothing.
//
// Keys are dotted names ("camera.changeAnglePerLine"), and the same key always
// means the same string in every file. Values are UTF-8. A value may contain
// {0}..{9} placeholders, which Fmt() fills in; the order is fixed by the
// English file so a translation may rearrange the sentence around them.
//
// Not localized: log lines (developer-facing), ini section and key names
// (the settings contract), and the section list in the SKSE Menu Framework
// sidebar, whose labels are baked in at registration and cannot be renamed
// while the game runs. In-page headings carry the localized names.

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace SD::Localization
{
	// Reads [Interface] sLanguage and loads that dictionary. Also loads en.json
	// as the fallback. Called from the menu registration; everything here also
	// initializes itself on first use, so the order cannot go wrong.
	void Initialize();

	// Every dictionary present in the Languages folder as (code, native name),
	// sorted by native name for the dropdown. The name comes from the file's
	// "$name" entry; a file without one falls back to its own code.
	[[nodiscard]] std::vector<std::pair<std::string, std::string>> Choices();

	// The active language code.
	[[nodiscard]] std::string_view Current();

	// Switches language and remembers the choice in SD_user.ini. Fails without
	// side effects if there is no dictionary for the code.
	bool Set(std::string_view a_code);

		// The text shown for a piece of English menu text: its translation in the
	// active language, or the English source itself when there is none - so a
	// missing file, a missing line or a line left empty always degrades to
	// readable English rather than to empty controls. a_source must be
	// null-terminated, which is true of every literal.
	[[nodiscard]] const char* Tr(std::string_view a_source);

	// Turns one format argument into the text a placeholder is replaced with.
	inline std::string ToArg(int a_value) { return std::to_string(a_value); }
	inline std::string ToArg(std::string_view a_value) { return std::string{ a_value }; }
	inline std::string ToArg(const char* a_value) { return a_value ? std::string{ a_value } : std::string{}; }

	// Shared by Fmt(): substitutes {0}..{9} into a pattern. Declared first so the
	// template below finds it by ordinary lookup.
	[[nodiscard]] std::string
	ReplacePlaceholders(std::string_view a_pattern, const std::vector<std::string>& a_args);

	// Tr(), with {0}..{9} filled from the arguments in order. Returns a
	// temporary; hand it to ImGui directly, which only reads the text for the
	// duration of the call.
	template <typename... Args>
	[[nodiscard]] std::string Fmt(std::string_view a_key, Args&&... a_args)
	{
		std::vector<std::string> args;
		(args.push_back(ToArg(std::forward<Args>(a_args))), ...);
		return ReplacePlaceholders(Tr(a_key), args);
	}

	// Diagnostics for the last language-save attempt: nullptr when the choice
	// persisted, otherwise a one-line explanation (shown on the About page).
	// A save can fail quietly under a mod manager's virtual file system, which
	// would otherwise silently revert the language on the next launch.
	[[nodiscard]] const char* LastSaveProblem();
}
