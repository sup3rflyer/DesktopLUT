#pragma once
// Getting DLC from zero: the release zip has no DLC, so the DLC tab's empty state hands the setup to the user's own
// coding agent (a prompt) and to the public guide. Everything that names a repository path, a command or a URL lives
// here, in one place; tests/test_dlc.cpp checks each of them against the repository, so a renamed doc breaks a test,
// not a user's setup.

#include <string>
#include <vector>

namespace dlc {

constexpr const char* kRepoUrl = "https://github.com/sup3rflyer/DesktopLUT";
constexpr const char* kRepoGitUrl = "https://github.com/sup3rflyer/DesktopLUT.git";
// The public guide: DLC's README, at its "Getting started" (GitHub's anchor for that heading).
constexpr const char* kGuideUrl = "https://github.com/sup3rflyer/DesktopLUT/blob/main/DLC/README.md#getting-started";
constexpr const char* kGuideDoc = "DLC/README.md";             // the file kGuideUrl shows
constexpr const char* kGuideHeading = "## Getting started";     // the heading its anchor names

// The repository paths and commands the setup prompt names (repository-relative, forward slashes); the test checks
// that every path exists and every command appears in the tracked docs.
struct SetupFacts {
    std::vector<std::string> paths;
    std::vector<std::string> docText;   // commands and tool paths, as the tracked docs write them
};
const SetupFacts& SetupPromptFacts();

// The user's profile folder (FOLDERID_Profile), "" when unknown. No file is touched.
std::wstring UserHome();
// Where the setup puts the repository: <home>\DesktopLUT; DLC is then <home>\DesktopLUT\DLC, which FolderCandidates
// lists (DesktopLUT finds it by itself). "" when `home` is "".
std::wstring SetupRepoFolder(const std::wstring& home);

// The request SET UP WITH YOUR ASSISTANT copies: get the repository to `repoFolder`, install DLC's requirements,
// check the meter, let DesktopLUT find the folder, then read the operator guide; no run. `appVersion`: this
// DesktopLUT's version ("3.0.0"), the tag to fall back to when DLC and the app disagree on the pipe. UTF-8.
std::string SetupPrompt(const std::wstring& repoFolder, const char* appVersion);

// ---- the DLC tab's COPY PROMPT requests (UTF-8, for Claude Code or another coding agent) -----------------------------
// `dlcName`: the display's name in DLC's profile (dlc::MatchDisplay); `liveName`: DesktopLUT's name for a display DLC
// has not met (the agent onboards it first). `hdr`: the mode shown.
std::string CalibratePrompt(const std::string& dlcName, bool hdr);
std::string OnboardCalibratePrompt(const std::string& liveName, bool hdr);
// Characterize: DLC's characterize flow measures the panel and the meter (noise, settle, native white / black,
// thermal) and writes the display's DIP record. The flow's command line as the operator guide gives it:
constexpr const char* kCharacterizeFlow = "--flow characterize --mode";   // + " SDR" / " HDR"
constexpr const char* kCharacterizeDoc = "DLC/docs/operator-guide.md";
std::string CharacterizePrompt(const std::string& dlcName, bool hdr);
std::string OnboardCharacterizePrompt(const std::string& liveName, bool hdr);

// ---- FALD: the + FALD empty state's PROFILE WITH YOUR ASSISTANT request (UTF-8) ---------------------------------
// Profiling a mini-LED panel's local dimming is DLC's fald_profile stage tool (one phase per call), as the operator
// guide's FALD section gives it. `displayName`: DesktopLUT's name for the display; `hdr`: the mode the panel file is
// for (a file belongs to the mode it was profiled in). The exported .bin is loaded in DesktopLUT by the user.
constexpr const char* kFaldProfileDoc = "DLC/docs/operator-guide.md";
constexpr const char* kFaldProfileHeading = "## 15. FALD panel profiling";   // the guide's section (checked by the test)
// The commands, phases and seam the request names, each as the guide writes it (tests/test_dlc.cpp checks both ways).
const std::vector<std::string>& FaldProfilePromptFacts();
std::string FaldProfilePrompt(const std::string& displayName, bool hdr);

}  // namespace dlc
