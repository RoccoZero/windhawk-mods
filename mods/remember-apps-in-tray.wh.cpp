// ==WindhawkMod==
// @id                  remember-apps-in-tray
// @name                Remember Apps in Tray
// @description         Right-click Close to remember which apps should go to the tray when minimized.
// @version             1.3.1
// @author              RoccoZero
// @github              https://github.com/RoccoZero
// @include             windhawk-mod-elevated.exe
// @include             windhawk.exe
// @compilerOptions     -ldwmapi -lshell32
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# Remember Apps in Tray

- **Right-click × (Close)** to save a rule and send the window to the tray.
  On Windhawk 2.0 the rule is added to **Settings → Application rules**. It
  applies on future minimizes. For Edge and Chrome, the shortcut also saves
  the current title so browser apps with different titles stay separate.
- **Right-click — (Minimize)** to send just this window to the tray. You can
  disable this shortcut in Settings if you already use another mod for it.
- **Left-click a window's tray icon** to restore it. **Right-click** for Restore,
  Close window, or Forget this rule. Close window asks the application to close
  normally, so it can still prompt you to save.
- **Click the Remember Apps in Tray icon** to see your rules. Edit or remove
  rules from Windhawk Settings. If Windhawk cannot write to Settings, the tray
  menu lets you remove rules stored locally by the shortcut.

In Windhawk Settings, **Send to tray on Close** also sends remembered windows
to the tray when you left-click their title-bar Close button. This is on by
default. Keyboard shortcuts such as Alt+F4 still close the window normally.

### Application rules

In **Settings → Application rules**, add one entry per application or title.
For example, enter **msedge.exe regex:^Chatwoot$** to match the Edge window
whose title is exactly Chatwoot. Other Edge windows keep their usual behavior.

- **msedge.exe** matches every eligible Edge window.
- **msedge.exe Chatwoot** matches Edge titles containing Chatwoot, ignoring case.
- **msedge.exe regex:^Chatwoot$** uses a case-sensitive ECMAScript expression.

Use the actual Windows window title. The rules apply when you minimize a
matching window or left-click its Close button. To keep the regular Close
behavior, turn off **Send to tray on Close**. Caption shortcuts work on
Windows 10 and 11.

Windhawk 2.0 uses its elevated tool host when available so the shortcuts also
work on elevated applications. A regular Windhawk installation can start the
elevated host for a user who can elevate. With portable Windhawk, run Windhawk
as administrator to use that host.

Unlike the catalog's [Minimize to tray](https://windhawk.net/mods/minimize-to-tray)
mod, which is designed for one-off hiding, the main feature here is remembering
applications and handling their future minimize events. Inspired by
[Trayy](https://github.com/alirezagsm/Trayy-Windows).

Windhawk restores hidden windows when the mod is disabled normally. If the
background process is forcibly terminated, enabling the mod again can recover
windows that were hidden before it exited.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- rightClickMinimize: true
  $name: Right-click Minimize to send a window to the tray
- closeToTray: true
  $name: Send to tray on Close
  $description: Left-clicking the title-bar Close button hides windows that match an application rule.
- applicationRules: [""]
  $name: Application rules
  $description: >-
    One rule per row. Enter an executable, an executable followed by part of the
    window title, or an executable followed by regex: and an ECMAScript title
    expression. Example: msedge.exe regex:^Chatwoot$
    Right-clicking Close adds a rule for that window on Windhawk 2.0.
*/
// ==/WindhawkModSettings==

#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <iomanip>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

constexpr wchar_t kControllerClass[] = L"WindhawkRememberAppsInTray";
constexpr wchar_t kHiddenProperty[] = L"Windhawk.RememberAppsInTray.Hidden";
constexpr wchar_t kRulesValue[] = L"Rules";
constexpr size_t kMaxRuleChars = 16000;
constexpr size_t kMaxRules = 64;
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kGestureMessage = WM_APP + 2;
constexpr UINT kSettingsMessage = WM_APP + 3;
constexpr UINT kStopMessage = WM_APP + 4;
constexpr UINT_PTR kMaintenanceTimer = 1;
constexpr UINT kRulesIcon = 1;

bool EqualIgnoringCase(std::wstring_view left, std::wstring_view right) {
    return left.size() == right.size() &&
           (left.empty() || CompareStringOrdinal(left.data(), static_cast<int>(left.size()),
                                                 right.data(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL);
}

struct Rule {
    std::wstring path;
    std::wstring windowClass;
    std::wstring title;

    bool Matches(const Rule& window) const {
        return EqualIgnoringCase(path, window.path) && EqualIgnoringCase(windowClass, window.windowClass) &&
               (title.empty() || title == window.title);
    }

    bool operator==(const Rule& other) const {
        return Matches(other) && title == other.title;
    }
};

struct ApplicationRule {
    std::wstring text;
    std::wstring executable;
    std::wstring title;
    std::optional<std::wregex> expression;
    std::optional<Rule> captured;
};

enum class Action : WPARAM { Hide, Remember, CloseToTray };

struct Gesture {
    HWND hwnd = nullptr;
    DWORD thread = 0;
    LRESULT hit = HTNOWHERE;
    Action action = Action::Hide;
};

struct TrayWindow {
    HWND hwnd;
    UINT id;
    std::wstring title;
    bool observedHidden = false;
    bool restoreRequested = false;
    bool iconAdded = true;
};

struct PendingMinimize {
    HWND hwnd;
    DWORD thread;
    ULONGLONG deadline;
};

HWND g_controller;
HANDLE g_thread;
HANDLE g_started;
HHOOK g_mouseHook;
HWINEVENTHOOK g_minimizeHook;
UINT g_taskbarCreated;
bool g_rulesIconAdded;
bool g_rightClickMinimize;
bool g_closeToTray;
bool g_inMenu;
bool g_stopping;
UINT g_nextIconId = kRulesIcon + 1;
Gesture g_rightGesture;
Gesture g_leftGesture;
std::vector<Rule> g_rules;
std::vector<ApplicationRule> g_applicationRules;
std::array<bool, kMaxRules> g_occupiedRuleSettings;
HANDLE g_settingsWriter;
std::optional<Rule> g_ruleBeingWritten;
bool g_publishRules;
std::vector<TrayWindow> g_windows;
std::vector<PendingMinimize> g_pendingMinimizes;

bool IsAppWindow(HWND hwnd) {
    if (!hwnd || hwnd == g_controller || !IsWindowVisible(hwnd) ||
        GetAncestor(hwnd, GA_ROOT) != hwnd || GetWindow(hwnd, GW_OWNER)) {
        return false;
    }

    LONG_PTR style = GetWindowLongPtr(hwnd, GWL_STYLE);
    LONG_PTR exStyle = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
    DWORD cloaked = 0;
    DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return (style & WS_CAPTION) == WS_CAPTION && (style & WS_SYSMENU) &&
           !(exStyle & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) && !cloaked;
}

Rule GetWindowIdentity(HWND hwnd) {
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) {
        return {};
    }

    wchar_t path[1024];
    DWORD length = ARRAYSIZE(path);
    BOOL found = QueryFullProcessImageNameW(process, 0, path, &length);
    CloseHandle(process);

    wchar_t windowClass[256];
    if (!found || !GetClassNameW(hwnd, windowClass, ARRAYSIZE(windowClass))) {
        return {};
    }

    wchar_t title[512]{};
    GetWindowTextW(hwnd, title, ARRAYSIZE(title));
    return {std::wstring(path, length), windowClass, title};
}

std::wstring_view ExecutableName(std::wstring_view path) {
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

auto FindSavedRule(const Rule& window) {
    return std::ranges::find_if(g_rules, [&](const Rule& rule) { return rule.Matches(window); });
}

bool MatchesApplicationRule(const ApplicationRule& rule, const Rule& window) {
    if (rule.captured) {
        return rule.captured->Matches(window);
    }

    if (!EqualIgnoringCase(rule.executable, ExecutableName(window.path))) {
        return false;
    }

    if (rule.expression) {
        try {
            return std::regex_search(window.title, *rule.expression);
        } catch (const std::regex_error&) {
            return false;
        }
    }

    if (rule.title.empty()) {
        return true;
    }

    return std::ranges::search(window.title, rule.title, [](wchar_t left, wchar_t right) {
        return EqualIgnoringCase({&left, 1}, {&right, 1});
    }).begin() != window.title.end();
}

bool HasRules() {
    return !g_rules.empty() || !g_applicationRules.empty();
}

bool IsRemembered(HWND hwnd) {
    if (!HasRules()) {
        return false;
    }

    Rule window = GetWindowIdentity(hwnd);
    return FindSavedRule(window) != g_rules.end() ||
           std::ranges::any_of(g_applicationRules, [&](const ApplicationRule& rule) { return MatchesApplicationRule(rule, window); });
}

std::wstring_view TrimRule(std::wstring_view text) {
    size_t start = text.find_first_not_of(L" \t");
    if (start == std::wstring_view::npos) {
        return {};
    }

    return text.substr(start, text.find_last_not_of(L" \t") - start + 1);
}

std::wstring DecodeTitle(std::wstring_view encoded);

void LoadApplicationRules() {
    g_applicationRules.clear();
    for (int i = 0; i < static_cast<int>(kMaxRules); ++i) {
        PCWSTR setting = Wh_GetStringSetting(L"applicationRules[%d]", i);
        std::wstring text(TrimRule(setting));
        Wh_FreeStringSetting(setting);

        g_occupiedRuleSettings[i] = !text.empty();
        if (text.empty()) {
            continue;
        }

        if (text.starts_with(L"window: ")) {
            std::wistringstream fields(text.substr(8));
            Rule captured;
            if (!(fields >> std::quoted(captured.path) >> std::quoted(captured.windowClass) >> std::quoted(captured.title)) ||
                captured.path.empty() || captured.windowClass.empty() || !(fields >> std::ws).eof()) {
                Wh_Log(L"Invalid captured window rule %d", i + 1);
                continue;
            }

            captured.title = DecodeTitle(captured.title);
            g_applicationRules.push_back({.text = std::move(text), .captured = std::move(captured)});
            continue;
        }

        size_t space = text.find_first_of(L" \t");
        ApplicationRule rule{.text = text, .executable = text.substr(0, space)};
        if (space != std::wstring::npos) {
            std::wstring_view title = TrimRule(std::wstring_view(text).substr(space + 1));
            if (title.starts_with(L"regex:")) {
                title.remove_prefix(6);
                if (title.empty() || title.size() > 512) {
                    Wh_Log(L"Invalid title expression in application rule %d", i + 1);
                    continue;
                }

                try {
                    rule.expression.emplace(title.begin(), title.end(), std::regex::ECMAScript | std::regex::optimize);
                } catch (const std::regex_error&) {
                    Wh_Log(L"Invalid title expression in application rule %d", i + 1);
                    continue;
                }
            } else {
                rule.title = title;
            }
        }

        g_applicationRules.push_back(std::move(rule));
    }
}

std::wstring EncodeTitle(std::wstring_view title) {
    constexpr wchar_t hex[] = L"0123456789abcdef";
    std::wstring encoded;
    for (wchar_t character : title) {
        unsigned int value = character;
        if (character == L'%' || character == L'|' || character == L'>' || character < L' ') {
            encoded += {L'%', hex[value >> 4], hex[value & 0xF]};
        } else {
            encoded += character;
        }
    }

    return encoded;
}

std::wstring DecodeTitle(std::wstring_view encoded) {
    constexpr std::wstring_view hex = L"0123456789abcdef";
    std::wstring title;
    for (size_t i = 0; i < encoded.size(); ++i) {
        if (encoded[i] == L'%' && i + 2 < encoded.size()) {
            size_t high = hex.find(encoded[i + 1]);
            size_t low = hex.find(encoded[i + 2]);
            if (high < 16 && low < 16) {
                title += static_cast<wchar_t>(high * 16 + low);
                i += 2;
                continue;
            }
        }

        title += encoded[i];
    }

    return title;
}

void LoadRules() {
    std::array<wchar_t, kMaxRuleChars + 1> buffer{};
    size_t length = Wh_GetStringValue(kRulesValue, buffer.data(), buffer.size());
    std::wstring_view rules(buffer.data(), length);
    while (!rules.empty() && g_rules.size() < kMaxRules) {
        size_t end = rules.find(L'>');
        std::wstring_view line = rules.substr(0, end);
        size_t separator = line.find(L'|');
        if (separator != 0 && separator != std::wstring_view::npos && separator + 1 < line.size()) {
            auto classAndTitle = line.substr(separator + 1);
            size_t titleSeparator = classAndTitle.find(L'|');
            Rule rule{std::wstring(line.substr(0, separator)), std::wstring(classAndTitle.substr(0, titleSeparator))};
            if (titleSeparator != std::wstring_view::npos) {
                rule.title = DecodeTitle(classAndTitle.substr(titleSeparator + 1));
            }

            if (std::ranges::find(g_rules, rule) == g_rules.end()) {
                g_rules.push_back(std::move(rule));
            }
        }

        rules.remove_prefix(end == std::wstring_view::npos ? rules.size() : end + 1);
    }
}

bool SaveRules(std::vector<Rule> rules) {
    std::wstring value;
    for (const Rule& rule : rules) {
        value += rule.path + L'|' + rule.windowClass;
        if (!rule.title.empty()) {
            value += L'|' + EncodeTitle(rule.title);
        }

        value += L'>';
    }

    if (rules.size() > kMaxRules || value.size() > kMaxRuleChars ||
        !Wh_SetStringValue(kRulesValue, value.c_str())) {
        Wh_Log(L"Could not save tray rules");
        return false;
    }

    g_rules = std::move(rules);
    return true;
}

auto FindCapturedRule(const Rule& rule) {
    return std::ranges::find_if(g_applicationRules, [&](const ApplicationRule& application) {
        return application.captured && *application.captured == rule;
    });
}

// Quote one argument for Windows command-line parsing. The window title is
// data even when it contains quotes, backslashes, or command-line switches.
std::wstring QuoteArgument(std::wstring_view argument) {
    std::wstring result = L"\"";
    size_t backslashes = 0;
    for (wchar_t character : argument) {
        if (character == L'\\') {
            ++backslashes;
            continue;
        }

        result.append(character == L'"' ? backslashes * 2 + 1 : backslashes, L'\\');
        result += character;
        backslashes = 0;
    }

    result.append(backslashes * 2, L'\\');
    result += L'"';
    return result;
}

HANDLE StartSettingsWriter(size_t index, const Rule& rule) {
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(nullptr, path, ARRAYSIZE(path));
    if (!length || length == ARRAYSIZE(path)) {
        return nullptr;
    }

    std::wstring cli(path, length);
    size_t slash = cli.find_last_of(L'\\');
    if (slash == std::wstring::npos) {
        return nullptr;
    }

    cli.replace(slash + 1, std::wstring::npos, L"windhawk-cli.exe");
    if (GetFileAttributesW(cli.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return nullptr;
    }

    std::wostringstream setting;
    setting << L"applicationRules[" << index << L"]=window: " << std::quoted(rule.path) << L' ' <<
               std::quoted(rule.windowClass) << L' ' << std::quoted(EncodeTitle(rule.title));
    std::wstring command = QuoteArgument(cli) + L" mod settings set --quiet " + QuoteArgument(WH_MOD_ID) + L' ' +
                           QuoteArgument(setting.str());
    STARTUPINFOW startup{.cb = sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(cli.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                        &startup, &process)) {
        Wh_Log(L"Could not start Windhawk settings writer");
        return nullptr;
    }

    CloseHandle(process.hThread);
    return process.hProcess;
}

void PublishRules() {
    if (g_settingsWriter) {
        if (WaitForSingleObject(g_settingsWriter, 0) == WAIT_TIMEOUT) {
            return;
        }

        DWORD code = 1;
        GetExitCodeProcess(g_settingsWriter, &code);
        CloseHandle(std::exchange(g_settingsWriter, nullptr));
        if (code != 0) {
            g_publishRules = false;
            g_ruleBeingWritten.reset();
            Wh_Log(L"Windhawk could not write the captured rule to Settings (exit code %lu)", code);
            return;
        }
    }

    auto written = std::exchange(g_ruleBeingWritten, std::nullopt);
    if (!std::exchange(g_publishRules, false) || g_rules.empty()) {
        return;
    }

    // Read the current list before choosing a free row, and keep the local copy
    // until Windhawk reports that the same rule is present in Settings.
    LoadApplicationRules();
    if (written && FindCapturedRule(*written) == g_applicationRules.end()) {
        Wh_Log(L"The saved rule is not visible in Windhawk Settings yet");
        return;
    }

    auto pending = g_rules;
    std::erase_if(pending, [](const Rule& rule) { return FindCapturedRule(rule) != g_applicationRules.end(); });
    if (pending.size() != g_rules.size() && !SaveRules(std::move(pending))) {
        return;
    }

    auto free = std::ranges::find(g_occupiedRuleSettings, false);
    if (!g_rules.empty() && free != g_occupiedRuleSettings.end()) {
        g_settingsWriter = StartSettingsWriter(free - g_occupiedRuleSettings.begin(), g_rules.front());
        if (g_settingsWriter) {
            g_ruleBeingWritten = g_rules.front();
            g_publishRules = true;
        }
    }
}

HICON CopyAppIcon(HWND hwnd) {
    DWORD_PTR result = 0;
    SendMessageTimeoutW(hwnd, WM_GETICON, ICON_SMALL2, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 40, &result);
    HICON icon = reinterpret_cast<HICON>(result ? result : GetClassLongPtrW(hwnd, GCLP_HICONSM));
    HICON copy = icon ? CopyIcon(icon) : nullptr;
    return copy ? copy : CopyIcon(LoadIconW(nullptr, IDI_APPLICATION));
}

bool AddIcon(UINT id, PCWSTR title, HWND app = nullptr) {
    HICON icon = app ? CopyAppIcon(app) : CopyIcon(LoadIconW(nullptr, IDI_INFORMATION));
    if (!icon) {
        return false;
    }

    NOTIFYICONDATAW data{.cbSize = sizeof(data), .hWnd = g_controller, .uID = id,
                        .uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP | NIF_SHOWTIP,
                        .uCallbackMessage = kTrayMessage, .hIcon = icon};
    wcsncpy_s(data.szTip, title, _TRUNCATE);
    bool added = Shell_NotifyIconW(NIM_ADD, &data);
    DestroyIcon(icon);

    if (added) {
        data.uVersion = NOTIFYICON_VERSION_4;
        if (!Shell_NotifyIconW(NIM_SETVERSION, &data)) {
            Shell_NotifyIconW(NIM_DELETE, &data);
            return false;
        }
    }

    return added;
}

void DeleteIcon(UINT id) {
    NOTIFYICONDATAW data{.cbSize = sizeof(data), .hWnd = g_controller, .uID = id};
    Shell_NotifyIconW(NIM_DELETE, &data);
}

void UpdateRulesIcon() {
    if (!HasRules() && g_rulesIconAdded) {
        DeleteIcon(kRulesIcon);
        g_rulesIconAdded = false;
    } else if (HasRules() && !g_rulesIconAdded) {
        g_rulesIconAdded = AddIcon(kRulesIcon, L"Remember Apps in Tray — saved rules");
    }
}

bool IsTracked(HWND hwnd) {
    return GetPropW(hwnd, kHiddenProperty) != nullptr;
}

bool RestoreWindow(HWND hwnd) {
    return IsTracked(hwnd) && ShowWindowAsync(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
}

bool HideWindow(HWND hwnd) {
    if (!IsAppWindow(hwnd) || IsTracked(hwnd)) {
        return false;
    }

    if (g_windows.size() >= 0xFFFF - kRulesIcon) {
        return false;
    }

    UINT id;
    do {
        id = g_nextIconId++;
        if (g_nextIconId > 0xFFFF) {
            g_nextIconId = kRulesIcon + 1;
        }
    } while (std::ranges::find(g_windows, id, &TrayWindow::id) != g_windows.end());

    wchar_t title[256] = L"Hidden window";
    if (!GetWindowTextW(hwnd, title, ARRAYSIZE(title))) {
        wcscpy_s(title, L"Hidden window");
    }

    if (!AddIcon(id, title, hwnd)) {
        return false;
    }

    if (!SetPropW(hwnd, kHiddenProperty, reinterpret_cast<HANDLE>(1)) || !ShowWindowAsync(hwnd, SW_HIDE)) {
        RemovePropW(hwnd, kHiddenProperty);
        DeleteIcon(id);
        return false;
    }

    g_windows.push_back({hwnd, id, title});
    return true;
}

void ForgetRule(Rule rule) {
    if (g_ruleBeingWritten == rule) {
        return;
    }

    auto rules = g_rules;
    if (!std::erase(rules, rule) || !SaveRules(std::move(rules))) {
        return;
    }

    for (auto& window : g_windows) {
        if (IsTracked(window.hwnd) && rule.Matches(GetWindowIdentity(window.hwnd))) {
            window.restoreRequested = RestoreWindow(window.hwnd);
        }
    }

    UpdateRulesIcon();
}

void HandleGesture(HWND hwnd, Action action) {
    if (!IsAppWindow(hwnd)) {
        return;
    }

    if (action == Action::Remember) {
        Rule rule = GetWindowIdentity(hwnd);
        if (rule.path.empty() || rule.windowClass.find_first_of(L"\r\n|>") != std::wstring::npos) {
            return;
        }

        std::wstring_view executable = ExecutableName(rule.path);
        if (!EqualIgnoringCase(executable, L"msedge.exe") && !EqualIgnoringCase(executable, L"chrome.exe")) {
            rule.title.clear();
        }

        if (std::ranges::find(g_rules, rule) == g_rules.end() && FindCapturedRule(rule) == g_applicationRules.end()) {
            auto rules = g_rules;
            rules.push_back(std::move(rule));
            if (!SaveRules(std::move(rules))) {
                return;
            }

            g_publishRules = true;
            UpdateRulesIcon();
        }
    }

    if (action != Action::CloseToTray || (g_closeToTray && IsRemembered(hwnd))) {
        HideWindow(hwnd);
    }
}

bool InCaptionButtons(HWND hwnd, POINT point) {
    RECT window{};
    RECT buttons{};
    if (!GetWindowRect(hwnd, &window) ||
        FAILED(DwmGetWindowAttribute(hwnd, DWMWA_CAPTION_BUTTON_BOUNDS, &buttons, sizeof(buttons)))) {
        return false;
    }

    point.x -= window.left;
    point.y -= window.top;
    return PtInRect(&buttons, point);
}

LRESULT CaptionHit(HWND hwnd, POINT point) {
    DWORD_PTR hit = HTNOWHERE;
    SendMessageTimeoutW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(point.x, point.y),
                        SMTO_ABORTIFHUNG | SMTO_BLOCK, 25, &hit);
    return hit;
}

LRESULT CALLBACK MouseHook(int code, WPARAM message, LPARAM data) {
    if (code != HC_ACTION || g_stopping ||
        (message != WM_RBUTTONDOWN && message != WM_RBUTTONUP &&
         message != WM_LBUTTONDOWN && message != WM_LBUTTONUP)) {
        return CallNextHookEx(nullptr, code, message, data);
    }

    bool right = message == WM_RBUTTONDOWN || message == WM_RBUTTONUP;
    Gesture& gesture = right ? g_rightGesture : g_leftGesture;
    POINT point = reinterpret_cast<const MSLLHOOKSTRUCT*>(data)->pt;
    if (message == WM_RBUTTONUP || message == WM_LBUTTONUP) {
        Gesture pressed = std::exchange(gesture, {});
        if (pressed.hwnd) {
            if (!g_inMenu && GetAncestor(WindowFromPoint(point), GA_ROOT) == pressed.hwnd &&
                GetWindowThreadProcessId(pressed.hwnd, nullptr) == pressed.thread &&
                InCaptionButtons(pressed.hwnd, point) && CaptionHit(pressed.hwnd, point) == pressed.hit) {
                PostMessageW(g_controller, kGestureMessage, static_cast<WPARAM>(pressed.action),
                             reinterpret_cast<LPARAM>(pressed.hwnd));
            }

            return 1;
        }
    } else if (!g_inMenu && (right || (g_closeToTray && HasRules()))) {
        HWND hwnd = GetAncestor(WindowFromPoint(point), GA_ROOT);
        if (hwnd && InCaptionButtons(hwnd, point) && IsAppWindow(hwnd)) {
            LRESULT hit = CaptionHit(hwnd, point);
            if ((right && (hit == HTCLOSE || (hit == HTMINBUTTON && g_rightClickMinimize))) ||
                (!right && hit == HTCLOSE && IsRemembered(hwnd))) {
                Action action = !right ? Action::CloseToTray : hit == HTCLOSE ? Action::Remember : Action::Hide;
                gesture = {hwnd, GetWindowThreadProcessId(hwnd, nullptr), hit, action};
                return 1;
            }
        }
    }

    return CallNextHookEx(nullptr, code, message, data);
}

void CALLBACK OnMinimize(HWINEVENTHOOK, DWORD, HWND hwnd, LONG object, LONG child, DWORD, DWORD) {
    if (object == OBJID_WINDOW && child == CHILDID_SELF && !g_stopping &&
        IsAppWindow(hwnd) && !IsTracked(hwnd) && IsRemembered(hwnd) &&
        std::ranges::find(g_pendingMinimizes, hwnd, &PendingMinimize::hwnd) == g_pendingMinimizes.end()) {
        g_pendingMinimizes.push_back({hwnd, GetWindowThreadProcessId(hwnd, nullptr), GetTickCount64() + 1000});
    }
}

void MaintainWindows() {
    PublishRules();
    ULONGLONG now = GetTickCount64();
    std::erase_if(g_pendingMinimizes, [now](const PendingMinimize& pending) {
        if (pending.deadline < now || GetWindowThreadProcessId(pending.hwnd, nullptr) != pending.thread) {
            return true;
        }

        if (!IsIconic(pending.hwnd)) {
            return false;
        }

        if (IsRemembered(pending.hwnd)) {
            HideWindow(pending.hwnd);
        }

        return true;
    });

    std::erase_if(g_windows, [](TrayWindow& window) {
        bool tracked = IsTracked(window.hwnd);
        if (tracked) {
            bool visible = IsWindowVisible(window.hwnd);
            window.observedHidden |= !visible;
            if ((!visible || IsIconic(window.hwnd)) || (!window.observedHidden && !window.restoreRequested)) {
                if (!window.iconAdded) {
                    window.iconAdded = AddIcon(window.id, window.title.c_str(), window.hwnd);
                }

                return false;
            }

            RemovePropW(window.hwnd, kHiddenProperty);
        }

        DeleteIcon(window.id);
        return true;
    });

    UpdateRulesIcon();
}

UINT ShowMenu(HMENU menu, POINT point) {
    if (point.x == -1 && point.y == -1) {
        GetCursorPos(&point);
    }

    SetForegroundWindow(g_controller);
    g_inMenu = true;
    UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                  point.x, point.y, 0, g_controller, nullptr);
    g_inMenu = false;
    PostMessageW(g_controller, WM_NULL, 0, 0);
    DestroyMenu(menu);
    return g_stopping ? 0 : command;
}

void ShowRulesMenu(POINT point) {
    auto rules = g_rules;
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }

    auto appendRule = [&](UINT flags, UINT_PTR id, std::wstring label) {
        for (size_t at = 0; (at = label.find(L'&', at)) != std::wstring::npos; at += 2) {
            label.insert(at, 1, L'&');
        }

        AppendMenuW(menu, MF_STRING | flags, id, label.c_str());
    };

    if (!rules.empty()) {
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Forget a locally saved rule");
        for (size_t i = 0; i < rules.size(); ++i) {
            const Rule& rule = rules[i];
            std::wstring label(ExecutableName(rule.path));
            label += L" — " + (rule.title.empty() ? rule.windowClass : rule.title);
            appendRule(g_ruleBeingWritten == rule ? MF_GRAYED : 0, i + 1, std::move(label));
        }
    }

    if (!g_applicationRules.empty()) {
        if (!rules.empty()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }

        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, L"Application rules from Windhawk Settings");
        for (const auto& rule : g_applicationRules) {
            if (rule.captured) {
                const Rule& captured = *rule.captured;
                std::wstring label(ExecutableName(captured.path));
                label += L" — " + (captured.title.empty() ? captured.windowClass : captured.title);
                appendRule(MF_GRAYED, 0, std::move(label));
            } else {
                appendRule(MF_GRAYED, 0, rule.text);
            }
        }
    }

    UINT command = ShowMenu(menu, point);
    if (command && command <= rules.size()) {
        ForgetRule(rules[command - 1]);
    }
}

void OnTrayIcon(UINT id, UINT event, POINT point) {
    bool select = event == WM_LBUTTONUP || event == NIN_KEYSELECT;
    if ((event != WM_CONTEXTMENU && !select) || g_inMenu) {
        return;
    }

    if (event == WM_CONTEXTMENU) {
        NOTIFYICONIDENTIFIER icon{.cbSize = sizeof(icon), .hWnd = g_controller, .uID = id};
        RECT bounds{};
        if (SUCCEEDED(Shell_NotifyIconGetRect(&icon, &bounds))) {
            point = {bounds.left, bounds.top};
        } else {
            GetCursorPos(&point);
        }
    }

    if (id == kRulesIcon) {
        ShowRulesMenu(point);
        return;
    }

    auto item = std::ranges::find(g_windows, id, &TrayWindow::id);
    if (item == g_windows.end() || !IsTracked(item->hwnd)) {
        return;
    }

    HWND hwnd = item->hwnd;
    UINT command = 1;
    if (!select) {
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }

        AppendMenuW(menu, MF_STRING, 1, L"Restore window");
        AppendMenuW(menu, MF_STRING, 2, L"Close window");
        if (FindSavedRule(GetWindowIdentity(hwnd)) != g_rules.end()) {
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 3, L"Forget this rule");
        }

        command = ShowMenu(menu, point);
    }

    item = std::ranges::find(g_windows, id, &TrayWindow::id);
    if (item == g_windows.end() || item->hwnd != hwnd || !IsTracked(hwnd)) {
        return;
    }

    switch (command) {
        case 1:
            item->restoreRequested = RestoreWindow(hwnd);
            if (item->restoreRequested) {
                SetForegroundWindow(hwnd);
            }
            break;
        case 2:
            // Restore first so a save prompt is usable if the app cancels closing.
            item->restoreRequested = RestoreWindow(hwnd);
            if (item->restoreRequested) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
            break;
        case 3: {
            auto rule = FindSavedRule(GetWindowIdentity(hwnd));
            if (rule != g_rules.end()) {
                ForgetRule(*rule);
            }

            break;
        }
    }
}

LRESULT CALLBACK ControllerProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (g_taskbarCreated && message == g_taskbarCreated) {
        g_rulesIconAdded = false;
        for (auto& window : g_windows) {
            window.iconAdded = false;
        }

        MaintainWindows();
        return 0;
    }

    switch (message) {
        case kTrayMessage:
            OnTrayIcon(HIWORD(lParam), LOWORD(lParam), {GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
            return 0;
        case kGestureMessage:
            if (!g_stopping) {
                HandleGesture(reinterpret_cast<HWND>(lParam), static_cast<Action>(wParam));
            }
            return 0;
        case kSettingsMessage:
            g_rightClickMinimize = Wh_GetIntSetting(L"rightClickMinimize");
            g_closeToTray = Wh_GetIntSetting(L"closeToTray");
            LoadApplicationRules();
            UpdateRulesIcon();
            return 0;
        case kStopMessage:
            g_stopping = true;
            if (g_inMenu) {
                EndMenu();
            }
            PostQuitMessage(0);
            return 0;
        case WM_TIMER:
            if (wParam == kMaintenanceTimer && !g_stopping) {
                MaintainWindows();
            }
            return 0;
    }

    return DefWindowProcW(hwnd, message, wParam, lParam);
}

BOOL CALLBACK RecoverWindow(HWND hwnd, LPARAM) {
    if (RestoreWindow(hwnd)) {
        RemovePropW(hwnd, kHiddenProperty);
    }

    return TRUE;
}

DWORD WINAPI ControllerThread(void*) {
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW windowClass{.lpfnWndProc = ControllerProc, .hInstance = instance, .lpszClassName = kControllerClass};
    if (!RegisterClassW(&windowClass)) {
        SetEvent(g_started);
        return 1;
    }

    // A hidden top-level window receives the TaskbarCreated broadcast.
    g_controller = CreateWindowExW(WS_EX_TOOLWINDOW, kControllerClass, L"Remember Apps in Tray",
                                   WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, instance, nullptr);

    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    // Explorer may be at a lower integrity level than the tool host.
    if (g_controller && g_taskbarCreated &&
        ChangeWindowMessageFilterEx(g_controller, kTrayMessage, MSGFLT_ALLOW, nullptr) &&
        ChangeWindowMessageFilterEx(g_controller, g_taskbarCreated, MSGFLT_ALLOW, nullptr)) {
        g_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, MouseHook, instance, 0);
        g_minimizeHook = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART,
                                       nullptr, OnMinimize, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    }

    if (g_mouseHook && g_minimizeHook && SetTimer(g_controller, kMaintenanceTimer, 150, nullptr)) {
        SendMessageW(g_controller, kSettingsMessage, 0, 0);
        LoadRules();
        g_publishRules = !g_rules.empty();
        UpdateRulesIcon();
        EnumWindows(RecoverWindow, 0);

        SetEvent(g_started);
        MSG message;
        while (GetMessageW(&message, nullptr, 0, 0) > 0) {
            DispatchMessageW(&message);
        }
    } else {
        Wh_Log(L"Could not start the tray controller");
        if (g_controller) {
            DestroyWindow(std::exchange(g_controller, nullptr));
        }

        SetEvent(g_started);
    }

    if (g_settingsWriter) {
        CloseHandle(std::exchange(g_settingsWriter, nullptr));
    }

    if (g_mouseHook) {
        UnhookWindowsHookEx(g_mouseHook);
    }

    if (g_minimizeHook) {
        UnhookWinEvent(g_minimizeHook);
    }

    if (g_controller) {
        for (const auto& window : g_windows) {
            if (RestoreWindow(window.hwnd)) {
                RemovePropW(window.hwnd, kHiddenProperty);
            }

            DeleteIcon(window.id);
        }

        DeleteIcon(kRulesIcon);
        DestroyWindow(g_controller);
    }

    UnregisterClassW(kControllerClass, instance);
    return 0;
}

}  // namespace

BOOL WhTool_ModInit() {
    g_started = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_started) {
        return FALSE;
    }

    g_thread = CreateThread(nullptr, 0, ControllerThread, nullptr, 0, nullptr);
    if (g_thread) {
        WaitForSingleObject(g_started, INFINITE);
    }

    CloseHandle(g_started);
    return g_thread && g_controller;
}

void WhTool_ModSettingsChanged() {
    PostMessageW(g_controller, kSettingsMessage, 0, 0);
}

void WhTool_ModUninit() {
    PostMessageW(g_controller, kStopMessage, 0, 0);
    WaitForSingleObject(g_thread, INFINITE);
    CloseHandle(g_thread);
}

#if __has_include(<windhawk_tool_mod.h>)
#include <windhawk_tool_mod.h>
#else
////////////////////////////////////////////////////////////////////////////////
// Windhawk tool mod implementation for mods which don't need to inject to other
// processes or hook other functions. Context:
// https://github.com/ramensoftware/windhawk/wiki/Mods-as-tools:-Running-mods-in-a-dedicated-process
//
// The mod will load and run in a dedicated windhawk.exe process.
//
// Paste the code below as part of the mod code, and use these callbacks:
// * WhTool_ModInit
// * WhTool_ModSettingsChanged
// * WhTool_ModUninit
//
// Currently, other callbacks are not supported.

bool g_isToolModProcessLauncher;
HANDLE g_toolModProcessMutex;

void WINAPI EntryPoint_Hook() {
    Wh_Log(L">");
    ExitThread(0);
}

BOOL Wh_ModInit() {
    DWORD sessionId;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sessionId) &&
        sessionId == 0) {
        return FALSE;
    }

    bool isExcluded = false;
    bool isToolModProcess = false;
    bool isCurrentToolModProcess = false;
    int argc;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLine(), &argc);
    if (!argv) {
        Wh_Log(L"CommandLineToArgvW failed");
        return FALSE;
    }

    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], L"-service") == 0 ||
            wcscmp(argv[i], L"-service-start") == 0 ||
            wcscmp(argv[i], L"-service-stop") == 0) {
            isExcluded = true;
            break;
        }
    }

    for (int i = 1; i < argc - 1; i++) {
        if (wcscmp(argv[i], L"-tool-mod") == 0) {
            isToolModProcess = true;
            if (wcscmp(argv[i + 1], WH_MOD_ID) == 0) {
                isCurrentToolModProcess = true;
            }
            break;
        }
    }

    LocalFree(argv);

    if (isExcluded) {
        return FALSE;
    }

    if (isCurrentToolModProcess) {
        g_toolModProcessMutex =
            CreateMutex(nullptr, TRUE, L"windhawk-tool-mod_" WH_MOD_ID);
        if (!g_toolModProcessMutex) {
            Wh_Log(L"CreateMutex failed");
            ExitProcess(1);
        }

        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            Wh_Log(L"Tool mod already running (%s)", WH_MOD_ID);
            ExitProcess(1);
        }

        if (!WhTool_ModInit()) {
            ExitProcess(1);
        }

        IMAGE_DOS_HEADER* dosHeader =
            (IMAGE_DOS_HEADER*)GetModuleHandle(nullptr);
        IMAGE_NT_HEADERS* ntHeaders =
            (IMAGE_NT_HEADERS*)((BYTE*)dosHeader + dosHeader->e_lfanew);

        DWORD entryPointRVA = ntHeaders->OptionalHeader.AddressOfEntryPoint;
        void* entryPoint = (BYTE*)dosHeader + entryPointRVA;

        Wh_SetFunctionHook(entryPoint, (void*)EntryPoint_Hook, nullptr);
        return TRUE;
    }

    if (isToolModProcess) {
        return FALSE;
    }

    g_isToolModProcessLauncher = true;
    return TRUE;
}

void Wh_ModAfterInit() {
    if (!g_isToolModProcessLauncher) {
        return;
    }

    WCHAR currentProcessPath[MAX_PATH];
    switch (GetModuleFileName(nullptr, currentProcessPath,
                              ARRAYSIZE(currentProcessPath))) {
        case 0:
        case ARRAYSIZE(currentProcessPath):
            Wh_Log(L"GetModuleFileName failed");
            return;
    }

    WCHAR
    commandLine[MAX_PATH + 2 +
                (sizeof(L" -tool-mod \"" WH_MOD_ID "\"") / sizeof(WCHAR)) - 1];
    swprintf_s(commandLine, L"\"%s\" -tool-mod \"%s\"", currentProcessPath,
               WH_MOD_ID);

    HMODULE kernelModule = GetModuleHandle(L"kernelbase.dll");
    if (!kernelModule) {
        kernelModule = GetModuleHandle(L"kernel32.dll");
        if (!kernelModule) {
            Wh_Log(L"No kernelbase.dll/kernel32.dll");
            return;
        }
    }

    using CreateProcessInternalW_t = BOOL(WINAPI*)(
        HANDLE hUserToken, LPCWSTR lpApplicationName, LPWSTR lpCommandLine,
        LPSECURITY_ATTRIBUTES lpProcessAttributes,
        LPSECURITY_ATTRIBUTES lpThreadAttributes, WINBOOL bInheritHandles,
        DWORD dwCreationFlags, LPVOID lpEnvironment, LPCWSTR lpCurrentDirectory,
        LPSTARTUPINFOW lpStartupInfo,
        LPPROCESS_INFORMATION lpProcessInformation,
        PHANDLE hRestrictedUserToken);
    CreateProcessInternalW_t pCreateProcessInternalW =
        (CreateProcessInternalW_t)GetProcAddress(kernelModule,
                                                 "CreateProcessInternalW");
    if (!pCreateProcessInternalW) {
        Wh_Log(L"No CreateProcessInternalW");
        return;
    }

    STARTUPINFO si{
        .cb = sizeof(STARTUPINFO),
        .dwFlags = STARTF_FORCEOFFFEEDBACK,
    };
    PROCESS_INFORMATION pi;
    if (!pCreateProcessInternalW(nullptr, currentProcessPath, commandLine,
                                 nullptr, nullptr, FALSE, NORMAL_PRIORITY_CLASS,
                                 nullptr, nullptr, &si, &pi, nullptr)) {
        Wh_Log(L"CreateProcess failed");
        return;
    }

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
}

void Wh_ModSettingsChanged() {
    if (g_isToolModProcessLauncher) {
        return;
    }

    WhTool_ModSettingsChanged();
}

void Wh_ModUninit() {
    if (g_isToolModProcessLauncher) {
        return;
    }

    WhTool_ModUninit();
    ExitProcess(0);
}
#endif
