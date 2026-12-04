// Hotkey Panel - in-game hotkey reference panel
// Copyright (C) 2026 StinkyPumpkin
// SPDX-License-Identifier: GPL-3.0-or-later
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU General Public License as published by the Free Software Foundation, either version 3 of the
// License, or (at your option) any later version.
//
// This program is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without
// even the implied warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
// General Public License for more details.
//
// You should have received a copy of the GNU General Public License along with this program. If
// not, see <https://www.gnu.org/licenses/>.

#include "PrismaUIBridge.h"
#include "JsonStore.h"
#include "InputHandler.h"
#include "BlockerMenu.h"
#include "KeyPress.h"
#include "PickMode.h"
#include "RemoteServer.h"
#include "HotkeyScan.h"
#include "UserIcons.h"
#include <vector>
#include <format>
#include <set>
#include <mutex>
#include <thread>
#include <chrono>
#include <functional>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <Windows.h>

static PrismaUIBridge* g_bridge = nullptr;

// --Claude 2026-10-01: config-file hotkey scan (HotkeyScan.cpp). Defined after SteadyMs().
static void RequestScan(bool force);
static std::atomic<bool> g_scanEnabled{ true };      // settings.scanConfigs, pushed by the panel
static std::atomic<long long> g_lastScanMs{ 0 };

// --Claude 2026-11-20: the user's own key pictures (Data/Icons). Read on a worker thread
// (pictures can be big) and sent only when the folder changed since the page last got them; a reloaded page
// gets them again. Checked when the page is ready and each time the panel opens.
static void SendUserIcons();
static long long SteadyMs();
static std::atomic<bool> g_iconsBusy{ false };
static std::mutex g_iconsMx;
static std::string g_iconsSent = "none";   // fingerprint of what the page has; "none" = nothing sent yet (a real one is empty or ends in a newline)

// --Claude focus recovery (ported from PEM, origin: archived sexlab-p-prism): after
// closing the panel, verify PrismaUI actually released focus AND its FocusMenu, retry
// via public API only, and if the focus/cursor state is still stuck, pulse the Console
// open->closed once — a menu cycle forces the engine to rebuild its cursor/menu input
// state. This automates the manual fix (opening and closing a menu
// clears it) for: mouse pointer stays on screen after closing the panel.
namespace HKPFocusRecovery {
namespace {
    using namespace std::chrono_literals;
    constexpr const char* kFocusMenu = "PrismaUI_FocusMenu";

    std::mutex g_lock;
    PRISMA_UI_API::IVPrismaUI2* g_api = nullptr;
    PrismaView g_view = 0;
    std::atomic<std::uint64_t> g_gen{0};
    std::atomic<bool> g_consoleOwned{false};

    // Minimal delayed-to-main-thread scheduler (detached worker; jobs hop via AddTask)
    class Scheduler {
    public:
        static Scheduler& Get() { static Scheduler s; return s; }
        void After(std::chrono::milliseconds delay, std::function<void()> task) {
            std::thread([delay, task = std::move(task)]() {
                std::this_thread::sleep_for(delay);
                if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask(task);
            }).detach();
        }
    };

    bool Current(std::uint64_t gen, PRISMA_UI_API::IVPrismaUI2*& api, PrismaView& view) {
        std::scoped_lock lk(g_lock);
        if (g_gen.load() != gen || !g_api || !g_view) return false;
        api = g_api; view = g_view;
        return true;
    }

    bool MenuOpen(const char* name) {
        auto* ui = RE::UI::GetSingleton();
        return ui && ui->IsMenuOpen(name);
    }

    void QueueMenu(const char* name, RE::UI_MESSAGE_TYPE type) {
        if (auto* q = RE::UIMessageQueue::GetSingleton()) q->AddMessage(name, type, nullptr);
    }

    void CloseOwnedConsole() {
        if (g_consoleOwned.exchange(false)) {
            SKSE::log::info("HKPFocusRecovery: closing recovery console");
            QueueMenu("Console", RE::UI_MESSAGE_TYPE::kHide);
        }
    }

    // --Claude 2026-09-28 (the console opened on every close): the panel can be
    // opened over a menu that keeps its own cursor - the MCM / Journal, and now the MCM key picker
    // opens it there on purpose. Closing it then leaves the Cursor Menu open because THAT menu owns
    // it, which the check below read as "cursor stuck" and answered with a console pulse, every
    // time. A menu that still owns the cursor rebuilds the cursor state itself when it closes (a
    // menu cycle is exactly what the pulse imitates), so never pulse while one is open.
    // Main thread (every caller runs inside an AddTask).
    bool OtherCursorMenuOpen(std::string& a_which) {
        if (PickMode::SmfWindowOpen()) { a_which = "SKSE Menu Framework window"; return true; }
        auto* ui = RE::UI::GetSingleton();
        if (!ui) return false;
        const auto cursor  = ui->GetMenu("Cursor Menu");
        const auto focus   = ui->GetMenu(kFocusMenu);
        const auto blocker = ui->GetMenu("HKP_Blocker");
        for (const auto& menu : ui->menuStack) {
            if (!menu || menu == cursor || menu == focus || menu == blocker) continue;
            if (!menu->menuFlags.any(RE::IMenu::Flag::kUsesCursor)) continue;
            for (const auto& item : ui->menuMap) {
                if (item.second.menu == menu) { a_which = item.first.c_str() ? item.first.c_str() : "?"; break; }
            }
            if (a_which.empty()) a_which = "a menu";
            return true;
        }
        return false;
    }

    void ConsolePulse(std::uint64_t gen, const char* why) {
        PRISMA_UI_API::IVPrismaUI2* api; PrismaView view;
        if (!Current(gen, api, view)) return;
        if (MenuOpen("Console")) return;               // user's own console — leave it
        std::string owner;
        if (OtherCursorMenuOpen(owner)) {
            SKSE::log::info("HKPFocusRecovery: no console pulse ({}) - '{}' is open and owns the cursor", why, owner);
            return;
        }
        bool expected = false;
        if (!g_consoleOwned.compare_exchange_strong(expected, true)) return;
        SKSE::log::warn("HKPFocusRecovery: console pulse ({}) - rebuild mouse/menu input state", why);
        QueueMenu("Console", RE::UI_MESSAGE_TYPE::kShow);
        // real time between show and hide is REQUIRED (prism: same-frame never works)
        Scheduler::Get().After(180ms, [gen]() { CloseOwnedConsole(); });
    }

    void VerifyCleanup(std::uint64_t gen, int attempt, bool needsPulse) {
        PRISMA_UI_API::IVPrismaUI2* api; PrismaView view;
        if (!Current(gen, api, view)) { CloseOwnedConsole(); return; }

        const bool ownFocus  = api->HasFocus(view);
        const bool anyFocus  = api->HasAnyActiveFocus();
        const bool focusMenu = MenuOpen(kFocusMenu);
        // --Claude HKP addition: the reported symptom is the CURSOR staying on screen
        // with focus already clean — Cursor Menu still open this long after teardown
        // (blocker closed, no Prisma focus) means the cursor state is stuck too.
        const bool cursorStuck = !anyFocus && !focusMenu &&
                                 MenuOpen("Cursor Menu");  // RE::CursorMenu::MENU_NAME (string_view in this CommonLib)

        if (!ownFocus && anyFocus) {
            ConsolePulse(gen, "another PrismaUI view holds focus");  // the pulse makes it yield
            return;
        }
        if (ownFocus && attempt < 3) {
            SKSE::log::warn("HKPFocusRecovery: still focused after close - retry Unfocus ({})", attempt + 1);
            api->Unfocus(view);
        }
        if (focusMenu) {
            SKSE::log::warn("HKPFocusRecovery: stale FocusMenu - ForceHide ({})", attempt + 1);
            QueueMenu(kFocusMenu, RE::UI_MESSAGE_TYPE::kForceHide);
        }
        if ((ownFocus || focusMenu) && attempt < 3) {
            Scheduler::Get().After(80ms, [gen, attempt]() { VerifyCleanup(gen, attempt + 1, true); });
            return;
        }
        // --Claude 2026-10-01 (a console flash on every close): the
        // pulse also fired when focus was merely slow to let go at the 90 ms check and everything
        // was clean by now - that was every "focus was stale at close" pulse in the log. Pulse
        // only for something still stuck at THIS check.
        if (ownFocus || focusMenu || cursorStuck) {
            ConsolePulse(gen, cursorStuck ? "Cursor Menu still open after close"
                            : ownFocus    ? "panel still focused"
                                          : "PrismaUI FocusMenu still open");
        } else if (needsPulse) {
            SKSE::log::info("HKPFocusRecovery: focus was slow to release at close, clean now - no console pulse");
        }
    }

    void CheckUnfocus(std::uint64_t gen, int attempt) {
        PRISMA_UI_API::IVPrismaUI2* api; PrismaView view;
        if (!Current(gen, api, view) || !api->IsValid(view)) return;

        if (api->HasFocus(view) && attempt < 5) {
            SKSE::log::warn("HKPFocusRecovery: waiting for Unfocus ({}/5)", attempt + 1);
            api->Unfocus(view);
            Scheduler::Get().After(70ms, [gen, attempt]() { CheckUnfocus(gen, attempt + 1); });
            return;
        }
        const bool stale = MenuOpen(kFocusMenu) || api->HasFocus(view);
        if (stale) QueueMenu(kFocusMenu, RE::UI_MESSAGE_TYPE::kHide);
        Scheduler::Get().After(90ms, [gen, stale]() { VerifyCleanup(gen, 0, stale); });
    }
}  // namespace

void Arm(PRISMA_UI_API::IVPrismaUI2* api, PrismaView view) {
    if (!api || !view) return;
    const auto gen = ++g_gen;
    { std::scoped_lock lk(g_lock); g_api = api; g_view = view; }
    Scheduler::Get().After(90ms, [gen]() { CheckUnfocus(gen, 0); });
}

void Cancel() {
    ++g_gen;
    CloseOwnedConsole();
}

bool IsConsoleOwned() { return g_consoleOwned.load(); }
}  // namespace HKPFocusRecovery

// --Claude font selector (ported from PEM): enumerate installed system font
// families via GDI and return them as a JSON string array. Runs once at DOM
// ready. WideCharToMultiByte(CP_UTF8) output is always valid UTF-8, so the
// Ultralight invoke can't be dropped for encoding.
static std::string BuildFontListJson()
{
    std::set<std::wstring> families;
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    HDC hdc = ::GetDC(nullptr);
    if (hdc) {
        ::EnumFontFamiliesExW(hdc, &lf,
            [](const LOGFONTW* lpelfe, const TEXTMETRICW*, DWORD, LPARAM lparam) -> int {
                auto* out = reinterpret_cast<std::set<std::wstring>*>(lparam);
                if (lpelfe && lpelfe->lfFaceName[0] != L'@')
                    out->insert(lpelfe->lfFaceName);
                return 1;
            },
            reinterpret_cast<LPARAM>(&families), 0);
        ::ReleaseDC(nullptr, hdc);
    }

    std::string json = "[";
    bool first = true;
    for (const auto& w : families) {
        int n = ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) continue;
        std::string u8(static_cast<size_t>(n) - 1, '\0');
        ::WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, u8.data(), n, nullptr, nullptr);
        std::string esc;
        esc.reserve(u8.size() + 2);
        for (char c : u8) {
            if (c == '\\' || c == '"') esc += '\\';
            esc += c;
        }
        if (!first) json += ",";
        first = false;
        json += "\"" + esc + "\"";
    }
    json += "]";
    return json;
}

// --Claude 2026-09-23 hotkey hub: the vanilla gameplay keyboard binds as [[dik,"Event"],...].
// Read from the control map FILE, so the user's own controlmap.txt is the truth:
//   1. My Games\Skyrim Special Edition\ControlMap_Custom.txt (written when you remap in game)
//   2. Data\Interface\Controls\PC\controlmap.txt (the MO2 winner, e.g. "Keyboard Controlmap.txt")
//   3. fallback: the live ControlMap, READ ONLY (writing it crashes the game).
// Only the "// Main Gameplay" block. Keyboard column: 0xff = unbound, "a,b" = either key
// (both taken), "a+b" = a combo, which does not occupy the bare key.
static std::string JsonEsc(const std::string& in)
{
    std::string esc;
    for (char c : in) { if (c == '\\' || c == '"') esc += '\\'; if (static_cast<unsigned char>(c) >= 0x20) esc += c; }
    return esc;
}

static bool ReadControlMapFile(const std::filesystem::path& path, std::string& json, bool& first, std::string& why)
{
    std::ifstream f(path);
    if (!f) return false;
    bool inGameplay = false;
    int binds = 0;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("//", 0) == 0) {
            if (inGameplay) break;   // next section header ends the gameplay block
            inGameplay = line.find("Main Gameplay") != std::string::npos;
            continue;
        }
        if (!inGameplay || line.empty()) continue;
        // columns are tab-separated, runs of tabs = one separator
        std::vector<std::string> cols;
        std::string cur;
        for (char c : line) {
            if (c == '\t') { if (!cur.empty()) { cols.push_back(cur); cur.clear(); } }
            else cur += c;
        }
        if (!cur.empty()) cols.push_back(cur);
        if (cols.size() < 2) continue;
        const std::string& ev = cols[0];
        std::string kb = cols[1];
        size_t start = 0;
        while (start <= kb.size()) {
            size_t comma = kb.find(',', start);
            std::string alt = kb.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            start = comma == std::string::npos ? kb.size() + 1 : comma + 1;
            if (alt.find('+') != std::string::npos) continue;          // combo
            const unsigned long code = std::strtoul(alt.c_str(), nullptr, 16);
            if (code == 0 || code >= 0xFF) continue;                   // unbound
            if (!first) json += ",";
            first = false;
            json += "[" + std::to_string(code) + ",\"" + JsonEsc(ev) + "\"]";
            ++binds;
        }
    }
    why = path.string() + " (" + std::to_string(binds) + " gameplay keys)";
    return true;
}

static std::string BuildGameKeysJson()
{
    namespace fs = std::filesystem;
    std::string json = "[";
    bool first = true;
    std::string why;
    bool ok = false;
    if (auto logDir = SKSE::log::log_directory())   // ...\My Games\Skyrim Special Edition\SKSE
        ok = ReadControlMapFile(logDir->parent_path() / "ControlMap_Custom.txt", json, first, why);
    if (!ok)
        ok = ReadControlMapFile(fs::current_path() / "Data" / "Interface" / "Controls" / "PC" / "controlmap.txt", json, first, why);
    if (!ok) {
        auto* cm = RE::ControlMap::GetSingleton();
        auto* ctx = cm ? cm->controlMap[RE::UserEvents::INPUT_CONTEXT_ID::kGameplay] : nullptr;
        if (ctx) {
            for (const auto& m : ctx->deviceMappings[RE::INPUT_DEVICE::kKeyboard]) {
                if (m.inputKey == 0 || m.inputKey >= 0xFF) continue;
                if (m.modifier != 0 && m.modifier < 0xFF) continue;
                if (!first) json += ",";
                first = false;
                json += "[" + std::to_string(m.inputKey) + ",\"" + JsonEsc(m.eventID.c_str() ? m.eventID.c_str() : "") + "\"]";
            }
        }
        why = "live ControlMap (no controlmap file found)";
    }
    SKSE::log::info("Game keys for conflicts/Move: {}", why);
    json += "]";
    return json;
}

// --Claude console guard (pattern proven in PEM, origin: archived sexlab-p-prism
// MenuVisibilitySink): the input sink's kStop SHOULD swallow tilde, but sink order is
// registration order — the game's own menu-input handling can run first and open the
// Console over the panel anyway. This closes it the instant it opens while the panel
// is visible. NO ControlMap manipulation — that route crashes (controlmap gotcha).
class HKPConsoleGuard final : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    static HKPConsoleGuard* GetSingleton() {
        static HKPConsoleGuard guard;
        return &guard;
    }
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event,
        RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (a_event && a_event->opening && a_event->menuName == "Console") {
            if (HKPFocusRecovery::IsConsoleOwned()) return RE::BSEventNotifyControl::kContinue;
            auto* bridge = PrismaUIBridge::GetSingleton();
            if (bridge && bridge->IsVisible()) {
                if (auto* queue = RE::UIMessageQueue::GetSingleton()) {
                    queue->AddMessage("Console", RE::UI_MESSAGE_TYPE::kHide, nullptr);
                    SKSE::log::info("HKPConsoleGuard: Console closed (opened over the panel)");
                }
            }
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

void PrismaUIBridge::RegisterConsoleGuard() {
    if (auto* ui = RE::UI::GetSingleton()) {
        ui->AddEventSink<RE::MenuOpenCloseEvent>(HKPConsoleGuard::GetSingleton());
        SKSE::log::info("HKPConsoleGuard: registered");
    }
}

// Fire a panel key for real: "<keyId>|<layerId>", e.g. "F5|default", "KeyB|long:ControlLeft",
// "Numpad3|double:AltLeft+ShiftLeft". The layer is whatever the panel is currently SHOWING, so
// what fires matches the label the user was looking at. Called from the in-game panel (Ultralight
// thread) and from the tablet remote (server thread), so everything is marshalled.
//
// --Claude 2026-09-15. Ordering matters and is not optional:
//   * HideUI() first, because InputHandler returns kStop for ALL input while the
//     panel is visible - a key sent now would be swallowed by our own sink - and
//     because most mods ignore hotkeys while a menu is open.
//   * KeyPress::Fire() then waits for input to be live before the down edge, since
//     HideUI only POSTS kHide; the menu is not gone when this task returns.
static void TriggerPanelKey(const std::string& payload, const char* from) {
    const auto pipe = payload.find('|');
    const std::string keyName = payload.substr(0, pipe);
    const std::string layerId = (pipe == std::string::npos) ? "default" : payload.substr(pipe + 1);

    const auto code = InputHandler::KeyNameToDXScanCode(keyName);
    if (!code) {
        SKSE::log::warn("{}: hkpTriggerKey: no scan code for '{}', ignoring", from, keyName);
        return;
    }

    std::vector<std::uint32_t> mods;
    KeyPress::Tap tap = KeyPress::Tap::kSingle;
    KeyPress::ParseLayer(layerId, mods, tap);

    SKSE::log::info("{}: hkpTriggerKey '{}' layer '{}' -> code {}", from, keyName, layerId, code);

    auto* task = SKSE::GetTaskInterface();
    if (!task) return;
    const bool remote = std::string_view(from) == "Remote";
    task->AddTask([mods, code, tap, remote]() {
        const bool wasVisible = g_bridge && g_bridge->IsVisible();
        if (wasVisible) {
            g_bridge->HideUI();
        }
        // --Claude 2026-10-01: a tablet press with the panel shut goes to whatever menu is open
        KeyPress::Fire(mods, code, tap, wasVisible || !remote);
    });
}

// --Claude 2026-09-23 hotkey hub: "source|dik". Asks the mod that owns `source` to move its key:
// SKSE mod event HKP_MoveHotkey (strArg = source, numArg = new DX scan code). The owner applies it
// and re-announces through HKP_SetHotkey, which is what actually moves the key in the panel; a
// refusal re-announces the old key.
static void MoveModHotkey(const std::string& s, const char* from) {
    const auto bar = s.rfind('|');
    if (bar == std::string::npos || bar == 0) return;
    std::string source = s.substr(0, bar);
    const float dik = static_cast<float>(std::atoi(s.c_str() + bar + 1));
    if (dik <= 0.0f) return;
    SKSE::log::info("{}: hkpMoveHotkey '{}' -> {}", from, source, dik);
    if (auto* task = SKSE::GetTaskInterface()) {
        task->AddTask([source = std::move(source), dik]() {
            if (auto* src = SKSE::GetModCallbackEventSource()) {
                SKSE::ModCallbackEvent evt{ RE::BSFixedString("HKP_MoveHotkey"),
                                            RE::BSFixedString(source), dik, nullptr };
                src->SendEvent(&evt);
            }
        });
    }
}

// --Claude 2026-09-30: what the tablet remote asks of the game. Server threads -> main thread.
static void SetRemoteHooks() {
    RemoteServer::Hooks hooks;
    hooks.press = [](const std::string& payload) { TriggerPanelKey(payload, "Remote"); };
    hooks.move  = [](const std::string& payload) { MoveModHotkey(payload, "Remote"); };
    // A tablet edited the panel: same file as an in-game save, and the in-game view reloads it
    // so its own next save can't put the old version back.
    hooks.saveState = [](const std::string& json) {
        JsonStore::Save(json);
        if (auto* task = SKSE::GetTaskInterface()) {
            task->AddTask([json]() {
                if (g_bridge) g_bridge->SendState(json);
            });
        }
    };
    hooks.status = [](const std::string& json) {
        if (auto* task = SKSE::GetTaskInterface()) {
            task->AddTask([json]() {
                if (g_bridge) g_bridge->SetRemoteInfo(json);
            });
        }
    };
    // --Claude 2026-12-05: a tablet added a picture - the in-game page gets the new list now (its own worker thread),
    // so a key the tablet just gave that picture shows it here too
    hooks.iconsChanged = []() { SendUserIcons(); };
    RemoteServer::SetHooks(std::move(hooks));
}

PrismaUIBridge* PrismaUIBridge::GetSingleton() {
    static PrismaUIBridge singleton;
    return &singleton;
}

bool PrismaUIBridge::Initialize() {
    if (m_ready) return true;
    SKSE::log::info("UIBridge: Initializing...");
    if (!UIHost::Init()) {
        SKSE::log::error("UIBridge: no web UI host - install Magelight UI (or PrismaUI)");
        return false;
    }

    g_bridge = this;
    SetRemoteHooks();
    RemoteServer::SetViewsDir(UIHost::PageRoot().generic_string());

    // Escape goes to the page (Magelight): its cascade closes dialogs first, then the panel.
    m_view = UIHost::Create("HotkeyPanel", "index.html", &PrismaUIBridge::OnDomReady, &PrismaUIBridge::OnHostExit, true);
    if (!m_view) {
        SKSE::log::error("UIBridge: Failed to create the view! ({})", UIHost::Name());
        return false;
    }
    m_ready = true;
    SKSE::log::info("UIBridge: Initialized on {}", UIHost::Name());
    return true;
}

// The page's DOM is ready (game thread on Magelight, Ultralight's thread on PrismaUI); again after a reload.
void PrismaUIBridge::OnDomReady(UIHost::ViewId) {
    SKSE::log::info("UIBridge: DOM ready!");
    if (!g_bridge) return;
    g_bridge->m_domReady = true;
    g_bridge->m_initialStateSent = false;   // a reloaded page needs its state again
    g_bridge->RegisterJSListeners();
    g_bridge->PushInitialState();
    // external hotkeys that arrived before the view existed (saved state is loaded now)
    for (const auto& js : g_bridge->m_pendingJS) g_bridge->InvokeJS(js);
    g_bridge->m_pendingJS.clear();
    RequestScan(false);   // lands after the saved state (calls run in order)
    {
        std::lock_guard lk(g_iconsMx);
        g_iconsSent = "none";   // a (re)loaded page has none
    }
    SendUserIcons();
    g_bridge->InvokeJS("HKP.setFonts(" + BuildFontListJson() + ")");
    auto keys = []() {
        const std::string gameKeys = BuildGameKeysJson();
        RemoteServer::SetGameKeys(gameKeys);
        if (g_bridge) g_bridge->InvokeJS("HKP.setGameKeys(" + gameKeys + ")");
    };
    if (UIHost::IsMagelight()) keys();   // already on the game thread
    else if (auto* tasks = SKSE::GetTaskInterface()) tasks->AddTask(keys);
}

// Magelight ended our UI mode itself (its own key, a load screen, ...): close the panel properly.
void PrismaUIBridge::OnHostExit() {
    SKSE::log::info("UIBridge: the host ended UI mode - closing the panel");
    if (g_bridge && g_bridge->IsVisible()) g_bridge->HideUI();
}

void PrismaUIBridge::Shutdown() {
    if (m_view) {
        UIHost::Destroy(m_view);
        m_view = 0;
    }
    m_ready = false;
    m_domReady = false;
    g_bridge = nullptr;
}

void PrismaUIBridge::RegisterJSListeners() {
    if (!m_view) return;

    // UI ready notification (currently unused but available for retry paths)
    UIHost::Listen(m_view, "hkpReady", [](const char* data) {
        SKSE::log::info("UI: hkpReady");
    });

    // JS → DLL: persist full state JSON
    UIHost::Listen(m_view, "hkpSaveState", [](const char* data) {
        if (!data) return;
        UIHost::Game([json = std::string(data)]() {
            SKSE::log::info("UI: hkpSaveState ({} bytes)", json.size());
            JsonStore::Save(json);
            RemoteServer::PublishState(json);
        });
    });

    // JS → DLL: user closed the UI from inside the panel (X button, etc.)
    UIHost::Listen(m_view, "hkpCloseUI", [](const char*) {
        SKSE::log::info("UI: hkpCloseUI");
        UIHost::Game([]() { if (g_bridge) g_bridge->HideUI(); });
    });

    // JS → DLL: the user left-clicked a labelled key in the panel. Close the panel
    // and fire that key for real, so whichever mod owns the hotkey acts on it.
    UIHost::Listen(m_view, "hkpTriggerKey", [](const char* data) {
        UIHost::Game([s = std::string(data ? data : "")]() { TriggerPanelKey(s, "UI"); });
    });

    // JS → DLL: settings push. Fired once on loadState (so we learn the
    // persisted toggle key) and whenever the user changes it in Settings.
    // Format: "enabled|keyName"   e.g. "1|F11", "0|", "1|KeyQ"
    UIHost::Listen(m_view, "hkpSetToggleKey", [](const char* data) {
        UIHost::Game([s = std::string(data ? data : "")]() {
        SKSE::log::info("UI: hkpSetToggleKey '{}'", s);
        auto pipe = s.find('|');
        if (pipe == std::string::npos) return;
        const bool enabled = (s.substr(0, pipe) == "1");
        std::string keyName = s.substr(pipe + 1);
        // --Claude 2026-10-12: "Shift+F24" = the toggle needs Shift held
        const bool shift = keyName.rfind("Shift+", 0) == 0;
        if (shift) keyName.erase(0, 6);
        const auto code = InputHandler::KeyNameToDXScanCode(keyName);
        InputHandler::GetSingleton()->SetToggleKey(code, enabled, shift);
        });
    });

    // JS → DLL: pause-on-show preference. No UI for this yet but kept for
    // forward compat — JS may dispatch it via dispatchToBridge('hkpSetPause').
    UIHost::Listen(m_view, "hkpSetPause", [](const char* data) {
        std::string s(data ? data : "");
        SKSE::log::info("UI: hkpSetPause '{}'", s);
        if (g_bridge) g_bridge->m_pauseOnShow = (s == "1");
    });

    // JS → DLL: "1" while any text box has focus (edit-name modal, profile modal,
    // inline mouse inputs), "0" when it blurs. Gates the close keys in InputHandler.
    UIHost::Listen(m_view, "hkpTextInput", [](const char* data) {
        if (g_bridge) g_bridge->SetTextInputActive(data && data[0] == '1');
    });

    // --Claude 2026-09-23 hotkey hub: JS → DLL "source|dik". Asks the mod that owns `source`
    // to move its key: SKSE mod event HKP_MoveHotkey (strArg = source, numArg = new DX scan
    // code). The owner applies it and re-announces through HKP_SetHotkey, which is what
    // actually moves the key in the panel; a refusal re-announces the old key.
    UIHost::Listen(m_view, "hkpMoveHotkey", [](const char* data) {
        UIHost::Game([s = std::string(data ? data : "")]() { MoveModHotkey(s, "UI"); });
    });

    // --Claude 2026-09-30: settings.remoteEnabled / remotePort, "1|8950". Starts or stops the
    // tablet remote; the answer comes back as HKP.setRemoteInfo(...) for the Settings row.
    UIHost::Listen(m_view, "hkpSetRemote", [](const char* data) {
        const std::string s = data ? data : "";
        const auto bar = s.find('|');
        const bool on = !s.empty() && s[0] == '1';
        const int port = bar == std::string::npos ? 0 : std::atoi(s.c_str() + bar + 1);
        UIHost::Game([on, port]() { RemoteServer::Configure(on, port); });
    });

    // --Claude 2026-09-28 MCM key picker. JS -> DLL "dik": the key the user clicked (and named) in
    // pick mode. Close the panel first - the input sink swallows everything while it is up - then
    // hand the key to SKSE's remap handler, which gives it to the MCM.
    UIHost::Listen(m_view, "hkpPickKey", [](const char* data) {
        const int code = data ? std::atoi(data) : 0;
        if (code <= 0) return;
        if (static_cast<std::uint32_t>(code) == InputHandler::GetSingleton()->GetToggleKey()) {
            SKSE::log::warn("UI: hkpPickKey {} is the panel's own key - not sent", code);
            return;
        }
        SKSE::log::info("UI: hkpPickKey {}", code);
        {
            UIHost::Game([code]() {
                if (g_bridge && g_bridge->IsPickManual()) {
                    g_bridge->FinishManualPick(static_cast<std::uint32_t>(code));   // SKSE Menu Framework page
                    return;
                }
                if (g_bridge && g_bridge->IsVisible()) g_bridge->HideUI();
                PickMode::InjectAfter(static_cast<std::uint32_t>(code), 150);
            });
        }
    });

    // "1" while the pick dialog (name + colour) is up: ESC/Enter belong to the dialog then.
    UIHost::Listen(m_view, "hkpPickModal", [](const char* data) {
        if (g_bridge) g_bridge->m_pickModal.store(data && data[0] == '1');
    });

    // Settings: open the panel when an MCM asks for a key ("1"/"0").
    UIHost::Listen(m_view, "hkpSetPickMode", [](const char* data) {
        const bool on = data && data[0] == '1';
        if (g_bridge && g_bridge->m_pickEnabled.exchange(on) != on)
            SKSE::log::info("UI: MCM key picker {}", on ? "ON" : "OFF");
    });

    // --Claude 2026-10-01: Settings "Mod keys from config files": "1" / "0", or "rescan".
    UIHost::Listen(m_view, "hkpScanConfigs", [](const char* data) {
        const std::string s = data ? data : "";
        if (s == "rescan") {
            UIHost::Game([]() { RequestScan(true); });
        } else {
            const bool on = s == "1";
            if (g_scanEnabled.exchange(on) != on) {
                SKSE::log::info("UI: config-file hotkey scan {}", on ? "ON" : "OFF");
                if (on) UIHost::Game([]() { RequestScan(true); });
            }
        }
    });

    SKSE::log::info("UIBridge: JS listeners registered");
}

void PrismaUIBridge::PushInitialState() {
    if (m_initialStateSent.exchange(true)) return;
    std::string json = JsonStore::Load();
    RemoteServer::PublishState(json);   // before SendState: the panel's reply may start the server
    if (json.empty()) {
        // First run — let the UI use its built-in DEFAULT_STATE
        SKSE::log::info("PrismaUIBridge: No saved state, UI will start with defaults");
        return;
    }
    SendState(json);
}

void PrismaUIBridge::ApplyExternalHotkey(std::uint32_t dik, const std::string& strArg) {
    // JSON string literal: safe to drop straight into the JS call.
    std::string q = "\"";
    for (const unsigned char c : strArg) {
        if (c == '"' || c == '\\') { q += '\\'; q += static_cast<char>(c); }
        else if (c < 0x20) { char buf[8]; std::snprintf(buf, sizeof(buf), "\\u%04x", c); q += buf; }
        else q += static_cast<char>(c);
    }
    q += "\"";
    const std::string js = "HKP.setExternalHotkey(" + std::to_string(dik) + "," + q + ")";
    SKSE::log::info("External hotkey: dik={} '{}'", dik, strArg);
    if (!m_domReady) { m_pendingJS.push_back(js); return; }
    InvokeJS(js);
}

void PrismaUIBridge::InvokeJS(const std::string& script) {
    if (!m_view || !m_domReady) return;
    UIHost::Call(m_view, script.c_str());
}

void PrismaUIBridge::ShowUI() {
    if (!m_ready || !m_view) return;
    if (m_visible.load()) return;

    // --Claude 2026-07-23: aligned to the MANDATED FollowerUI/PEM pattern
    // (feedback-prismaui-blockermenu): blocker (kPausesGame) open FIRST, then Show,
    // then Focus(view, false) — pause comes from the blocker (Focus-pause deadlocks
    // the JS close callback) and PrismaUI's own FocusMenu stays ENABLED. That focus
    // shell is what handles ESC at the ENGINE level; suppressing it (the old
    // disableFocusMenu=true) let ESC fall through to the vanilla pause action
    // ("close also brings up the esc menu") and left the cursor stuck after close.
    //
    // FAILED APPROACHES (kept for the historical record):
    //   - enabledControls snapshot+restore   — locked Alt-Start cell
    //   - ignoreKeyboardMouse (doodlum)      — blocks mouse, breaks alt-tab
    //   - AllowTextInput + in-place zero     — engine state corrupted, Tab/Tween blocked
    HKPFocusRecovery::Cancel();
    BlockerMenu::Open();

    m_visible.store(true);
    m_shownMs.store(SteadyMs());
    UIHost::Show(m_view, true);
    UIHost::Focus(m_view);

    InvokeJS("HKP.show()");
    SKSE::log::info("UIBridge: UI shown on {} (blocker pauses)", UIHost::Name());
    RequestScan(false);   // a key changed in a mod's menu since the last look shows up while it's open
    SendUserIcons();      // pictures added to the folder since the last look
}

static long long SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Scans on a worker thread; the result goes to the panel on the main thread. Unforced requests
// (game start, panel opened) are skipped while off, and within 15 s of the last one.

static void RequestScan(bool force) {
    if (!force && !g_scanEnabled.load()) return;
    const auto now = SteadyMs();
    if (!force && g_lastScanMs.load() != 0 && now - g_lastScanMs.load() < 15000) return;
    g_lastScanMs = now;
    HotkeyScan::Start([](std::string json) {
        if (auto* task = SKSE::GetTaskInterface()) {
            task->AddTask([json = std::move(json)]() {
                if (g_bridge) g_bridge->SetScannedHotkeys(json);
            });
        }
    });
}

static void SendUserIcons() {
    if (g_iconsBusy.exchange(true)) return;
    std::thread([]() {
        const std::string sig = UserIcons::Signature();
        bool same;
        {
            std::lock_guard lk(g_iconsMx);
            same = sig == g_iconsSent;
        }
        if (same) { g_iconsBusy = false; return; }
        const auto t0 = SteadyMs();
        int count = 0;
        std::size_t bytes = 0;
        std::string json = UserIcons::BuildJson(true, &count, &bytes);
        SKSE::log::info("UserIcons: {} pictures of the user's own ({} KB) read in {} ms", count, bytes / 1024, SteadyMs() - t0);
        if (auto* task = SKSE::GetTaskInterface()) {
            task->AddTask([json = std::move(json), sig]() {
                if (g_bridge && g_bridge->SetUserIcons(json)) {
                    std::lock_guard lk(g_iconsMx);
                    g_iconsSent = sig;
                }
            });
        }
        g_iconsBusy = false;
    }).detach();
}

bool PrismaUIBridge::PickJustOpened() const {
    return m_pickActive.load() && SteadyMs() - m_pickOpenedMs.load() < 1000;
}

void PrismaUIBridge::ShowPick(const std::string& a_infoJson) {
    if (!m_ready || !m_view || !m_domReady || IsVisible()) return;
    m_pickModal.store(false);
    m_pickActive.store(true);
    m_pickOpenedMs.store(SteadyMs());
    PickMode::HoldMenuRemap(true);   // or the menu cursor stays frozen under the panel
    ShowUI();
    InvokeJS("HKP.startPick(" + a_infoJson + ")");
}

void PrismaUIBridge::ShowManualPick() {
    if (!m_ready || !m_view || !m_domReady || IsVisible()) return;
    PickMode::SmfSetOverlay(true);   // SMF hands every key and click to us until HideUI
    m_pickModal.store(false);
    m_pickActive.store(true);
    m_pickManual.store(true);
    m_pickOpenedMs.store(SteadyMs());
    ShowUI();
    InvokeJS("HKP.startPick({\"manual\":true,\"current\":-1})");
    SKSE::log::info("PrismaUIBridge: key picker opened over an SKSE Menu Framework window");
}

void PrismaUIBridge::FinishManualPick(std::uint32_t a_code) {
    HideUI();                     // releases SMF first, so the key lands in the waiting mod
    PickMode::SmfInject(a_code);
}

void PrismaUIBridge::HideUI() {
    if (!m_ready || !m_view || !IsVisible()) return;
    m_visible.store(false);
    m_hiddenMs.store(SteadyMs());
    m_textInput.store(false);  // never leave the text-input gate armed after close
    m_pickModal.store(false);
    if (m_pickActive.exchange(false)) SKSE::log::info("PrismaUIBridge: key picker closed");
    if (m_pickManual.exchange(false)) PickMode::SmfSetOverlay(false);
    PickMode::HoldMenuRemap(false);   // SkyUI's remap mode back before any key is sent
    InvokeJS("HKP.hide()");
    UIHost::Unfocus(m_view);
    UIHost::Show(m_view, false);

    if (BlockerMenu::IsOpen()) BlockerMenu::Close();

    // --Claude: verify PrismaUI actually let go (focus, FocusMenu, cursor);
    // self-heals the "mouse pointer still on screen after close" report.
    // PrismaUI only: Magelight's UI mode releases the cursor and input itself.
    if (auto* prisma = UIHost::PrismaApi()) HKPFocusRecovery::Arm(prisma, m_view);

    // --Claude 2026-07-25: same fix as TFCam - a paused cursor menu can strand
    // ThirdPersonState with freeRotationEnabled=false, so after close the mouse yaw
    // steers the ACTOR instead of orbiting the camera (wrong under True Directional
    // Movement). Re-assert one tick after the menu-close settles.
    if (auto* tasks = SKSE::GetTaskInterface()) {
        tasks->AddTask([]() {
            auto* cam = RE::PlayerCamera::GetSingleton();
            if (!cam || REL::Module::IsVR()) return;   // VR keeps its camera states elsewhere
            auto& third = cam->GetRuntimeData().cameraStates[RE::CameraState::kThirdPerson];
            if (third && cam->currentState.get() == third.get()) {
                auto* tps = static_cast<RE::ThirdPersonState*>(third.get());
                if (!tps->freeRotationEnabled) {
                    tps->freeRotationEnabled = true;
                    SKSE::log::info("HKP: third-person free rotation was OFF after close - re-enabled");
                }
            }
        });
    }

    SKSE::log::info("UIBridge: UI hidden");
}

void PrismaUIBridge::ToggleUI() {
    if (!m_ready || !m_view) return;
    if (IsVisible()) HideUI(); else ShowUI();
}

bool PrismaUIBridge::HiddenWithin(long long a_ms) const {
    const auto t = m_hiddenMs.load();
    return t != 0 && SteadyMs() - t < a_ms;
}

bool PrismaUIBridge::ShownWithin(long long a_ms) const {
    const auto t = m_shownMs.load();
    return t != 0 && SteadyMs() - t < a_ms;
}

bool PrismaUIBridge::IsVisible() const {
    return m_ready && m_visible.load();
}

bool PrismaUIBridge::IsAnyPrismaViewFocused() const {
    return m_ready && UIHost::AnyFocus();
}

void PrismaUIBridge::SendState(const std::string& json) {
    // Pass JSON as a JS string literal via base64 would be safer, but PEM
    // precedent just passes JSON directly as an object. We wrap in a try/parse.
    // Escape quotes + backslashes + newlines for safe JS literal.
    std::string esc;
    esc.reserve(json.size() + 16);
    for (char c : json) {
        switch (c) {
            case '\\': esc += "\\\\"; break;
            case '\'': esc += "\\'"; break;
            case '\n': esc += "\\n"; break;
            case '\r': esc += "\\r"; break;
            case '\t': esc += "\\t"; break;
            default:   esc += c; break;
        }
    }
    InvokeJS(std::format("HKP.loadState('{}')", esc));
}
