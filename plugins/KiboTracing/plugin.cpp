#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "kibo_engine.hpp"
#include "plugin_metadata.hpp"
#include "settings.hpp"

#include <cabbird/sdk/cpp.hpp>
#include <cabbird/sdk/localization.hpp>
#include <cabbird/sdk/services/game_lifecycle.h>
#include <cabbird/sdk/services/ui_resources.h>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using cabbird::sdk::Ok;
using cabbird::sdk::StringView;
using cabbird::sdk::Succeeded;
using namespace kibo_tracing;

CabbirdStatusV1 MakeStatus(std::uint32_t code) noexcept {
    return {code, 0u, {nullptr, 0u}};
}

#define HAS_UI_FIELD(table, field) \
    ((table) != nullptr && \
     (table)->struct_size >= offsetof(CabbirdUiServiceV1, field) + sizeof((table)->field) && \
     (table)->field != nullptr)

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}

    cabbird::sdk::Localizer text;
    SettingsStore store;
    Settings settings{};
    std::mutex settingsMutex;

    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdTextureServiceV1* textures{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};

    CabbirdGenerationHandleV1 window{};
    CabbirdGenerationHandleV1 stopCleanup{};

    KiboEngine engine;

    std::atomic<bool> running{};
    std::atomic<bool> forceRescan{true};

    // Render-domain only state.
    char searchBuf[128]{};
    std::int32_t selectedElementId{0};

    std::mutex logMutex;
    std::string lastWarning;
};

void LogWarningOnce(Context& c, std::string_view message) noexcept {
    if (message.empty() || !c.core || !c.core->log) return;
    try {
        std::scoped_lock lock(c.logMutex);
        if (c.lastWarning == message) return;
        c.lastWarning = std::string(message);
        const std::string line = "Kibo Tracing: " + c.lastWarning;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(line));
    } catch (...) {}
}

bool MatchesSearchTokens(const std::string& haystackLower, std::string_view rawQuery) {
    if (rawQuery.empty()) return true;
    const std::string queryLower = ToLowerAsciiUtf8(rawQuery);
    std::size_t pos = 0;
    while (pos < queryLower.size()) {
        while (pos < queryLower.size() && queryLower[pos] == ' ') ++pos;
        if (pos >= queryLower.size()) break;
        const std::size_t start = pos;
        while (pos < queryLower.size() && queryLower[pos] != ' ') ++pos;
        const std::string_view token(queryLower.data() + start, pos - start);
        if (!token.empty() && haystackLower.find(token) == std::string::npos) {
            return false;
        }
    }
    return true;
}

bool HasElement(const KiboFamilyEntry& fam, std::int32_t elementId) noexcept {
    if (elementId <= 0) return true;
    return std::find(fam.elementIds.begin(), fam.elementIds.end(), elementId) != fam.elementIds.end();
}

struct TickPayload {
    Context* context{};
    Settings settings{};
    CabbirdUnityPlayerSnapshotV1 player{};
    bool forceRescan{};
    std::string warning;
};

CabbirdStatusV1 CABBIRD_CALL RunGameTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& p = *static_cast<TickPayload*>(raw);
        if (!api || !p.context) return MakeStatus(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
        p.context->engine.Tick(*api, p.player, p.settings, p.context->textures, p.forceRescan, p.warning);
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

struct BossSkipFallbackPayload {
    Context* context{};
    Settings settings{};
};

CabbirdStatusV1 CABBIRD_CALL RunBossSkipFallback(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& p = *static_cast<BossSkipFallbackPayload*>(raw);
        if (!api || !p.context) return MakeStatus(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
        p.context->engine.TickBossCutsceneSkipFallback(*api, p.settings);
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL RunGameCleanup(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (api) {
            c.engine.CleanupGame(*api);
        }
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL OnGameStopCleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false, std::memory_order_release);
        if (!c.il2cpp || !c.il2cpp->with_runtime_v2) return Ok();
        return c.il2cpp->with_runtime_v2(c.il2cpp->user, RunGameCleanup, &c);
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

bool DrawSelectableButton(const CabbirdUiServiceV1* ui, std::string_view label, float width, float height,
                          bool selected, bool enabled = true) noexcept {
    if (HAS_UI_FIELD(ui, button_selected)) {
        return ui->button_selected(ui->user, StringView(label), width, height, selected ? 1 : 0,
                                   enabled ? 1 : 0) != 0;
    }
    if (HAS_UI_FIELD(ui, button_enabled)) {
        return ui->button_enabled(ui->user, StringView(label), width, height, enabled ? 1 : 0) != 0;
    }
    return ui->button(ui->user, StringView(label), width, height) != 0;
}

void DrawTextWrappedOrPlain(const CabbirdUiServiceV1* ui, std::string_view text) noexcept {
    if (HAS_UI_FIELD(ui, text_wrapped)) {
        ui->text_wrapped(ui->user, StringView(text));
    } else {
        ui->text(ui->user, StringView(text));
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** instance) noexcept {
    if (!host || !instance) return MakeStatus(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *instance = nullptr;
    try {
        auto ctx = std::make_unique<Context>(host);
        const cabbird::sdk::Host services(host);

        const auto core = services.Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID,
                                                               CABBIRD_CORE_SERVICE_V1_VERSION);
        const auto ui = services.Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID, CABBIRD_UI_SERVICE_V1_VERSION);
        const auto windows = services.Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID,
                                                                    CABBIRD_WINDOW_SERVICE_V1_VERSION);
        const auto il2cpp = services.Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V1_ID,
                                                                   CABBIRD_IL2CPP_SERVICE_V2_VERSION);
        const auto player = services.Query<CabbirdUnityPlayerServiceV1>(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID,
                                                                        CABBIRD_UNITY_PLAYER_SERVICE_V1_VERSION);
        const auto lifecycle = services.Query<CabbirdGameLifecycleServiceV1>(
            CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_VERSION);

        if (!core || !ui || !windows || !il2cpp || !player || !lifecycle) {
            return MakeStatus(CABBIRD_STATUS_V1_UNAVAILABLE);
        }
        if (il2cpp->struct_size < sizeof(CabbirdIl2CppServiceV2) || !il2cpp->with_runtime_v2 ||
            !il2cpp->release_handles || windows->struct_size < sizeof(CabbirdWindowServiceV1) ||
            !windows->register_window || !windows->release_window || !windows->state || !windows->begin ||
            !windows->end || player->struct_size < sizeof(CabbirdUnityPlayerServiceV1) || !player->snapshot ||
            lifecycle->struct_size < sizeof(CabbirdGameLifecycleServiceV1) || !lifecycle->register_stop_cleanup ||
            !lifecycle->unregister_stop_cleanup) {
            return MakeStatus(CABBIRD_STATUS_V1_UNAVAILABLE);
        }

        ctx->core = core.get();
        ctx->ui = ui.get();
        ctx->windows = windows.get();
        ctx->il2cpp = il2cpp.get();
        ctx->player = player.get();
        ctx->lifecycle = lifecycle.get();

        // Optional texture service for displaying final-stage pixel sprites.
        const auto textures = services.Query<CabbirdTextureServiceV1>(CABBIRD_TEXTURE_SERVICE_V1_ID,
                                                                      CABBIRD_TEXTURE_SERVICE_V1_VERSION);
        if (textures &&
            textures->struct_size >= offsetof(CabbirdTextureServiceV1, draw) + sizeof(textures->draw) &&
            textures->request && textures->release && textures->state && textures->draw) {
            ctx->textures = textures.get();
        }

        {
            std::scoped_lock lock(ctx->settingsMutex);
            ctx->store.Bind(host, ctx->settings);
            Sanitize(ctx->settings);
        }

        *instance = ctx.release();
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    if (!raw) return MakeStatus(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        auto& c = *static_cast<Context*>(raw);
        const std::string title = c.text.Text("window.title", "Kibo Tracing");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("kibo_tracing.main");
        spec.title = StringView(title);
        spec.initial_width = 520.0f;
        spec.initial_height = 660.0f;
        spec.minimum_width = 400.0f;
        spec.minimum_height = 420.0f;
        spec.maximum_width = 1100.0f;
        spec.maximum_height = 1200.0f;
        spec.default_open = 1;

        const auto winStatus = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(winStatus) || c.window.id == 0u) {
            return winStatus;
        }

        const auto cleanupStatus =
            c.lifecycle->register_stop_cleanup(c.lifecycle->user, OnGameStopCleanup, &c, &c.stopCleanup);
        if (!Succeeded(cleanupStatus) || c.stopCleanup.id == 0u) {
            static_cast<void>(c.windows->release_window(c.windows->user, std::exchange(c.window, {})));
            return cleanupStatus;
        }

        c.forceRescan.store(true, std::memory_order_release);
        c.running.store(true, std::memory_order_release);
        return Ok();
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    if (!raw) return MakeStatus(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false, std::memory_order_release);

        bool allOk = true;
        if (c.stopCleanup.id != 0u && c.lifecycle && c.lifecycle->unregister_stop_cleanup) {
            const auto st =
                c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, std::exchange(c.stopCleanup, {}));
            if (!Succeeded(st) && st.code != CABBIRD_STATUS_V1_NOT_FOUND) allOk = false;
        }
        // Release any remaining host textures and fallback IL2CPP GC handles.
        c.engine.ReleaseFallbackHandles(c.il2cpp, c.textures);
        if (!c.store.Stop()) allOk = false;
        if (c.window.id != 0u && c.windows && c.windows->release_window) {
            const auto st = c.windows->release_window(c.windows->user, std::exchange(c.window, {}));
            if (!Succeeded(st) && st.code != CABBIRD_STATUS_V1_NOT_FOUND) allOk = false;
        }

        return allOk ? Ok() : MakeStatus(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        return MakeStatus(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        delete static_cast<Context*>(raw);
    } catch (...) {}
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load(std::memory_order_acquire)) return;

        Settings settings{};
        {
            std::scoped_lock lock(c.settingsMutex);
            settings = c.settings;
        }

        CabbirdUnityPlayerSnapshotV1 playerSnap{sizeof(playerSnap)};
        if (!Succeeded(c.player->snapshot(c.player->user, &playerSnap)) ||
            (playerSnap.flags & CABBIRD_UNITY_PLAYER_V1_VALID) == 0u) {
            c.engine.NotifyPlayerUnavailable();
            if (settings.autoSkipFieldBossCutscene != 0) {
                BossSkipFallbackPayload fallback{&c, settings};
                static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, RunBossSkipFallback, &fallback));
            }
            return;
        }

        TickPayload payload{};
        payload.context = &c;
        payload.settings = settings;
        payload.player = playerSnap;
        payload.forceRescan = c.forceRescan.exchange(false, std::memory_order_acq_rel);

        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, RunGameTick, &payload));
        if (!payload.warning.empty()) {
            LogWarningOnce(c, payload.warning);
        }
    } catch (...) {}
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!ui || !HAS_UI_FIELD(ui, text) || !HAS_UI_FIELD(ui, checkbox) || !HAS_UI_FIELD(ui, button) ||
            !HAS_UI_FIELD(ui, separator) || c.window.id == 0u) {
            return;
        }

        CabbirdWindowStateV1 state{sizeof(state)};
        if (!Succeeded(c.windows->state(c.windows->user, c.window, &state)) || state.open == 0) {
            return;
        }
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0u, &visible))) {
            return;
        }
        struct EndWin {
            const CabbirdWindowServiceV1* windows;
            CabbirdGenerationHandleV1 handle;
            ~EndWin() { static_cast<void>(windows->end(windows->user, handle)); }
        } endWin{c.windows, c.window};

        if (visible == 0) return;

        const UiSnapshot snap = c.engine.SnapshotUi();

        std::scoped_lock lock(c.settingsMutex);
        const Settings before = c.settings;

        // 1. Live tracking status header (supports single and multiple Kibo families).
        if (!snap.worldReady) {
            DrawTextWrappedOrPlain(ui, c.text.Text("status.world_not_ready", "Status: Waiting to enter world"));
        } else if (!snap.catalogReady) {
            DrawTextWrappedOrPlain(ui, c.text.Text("status.loading_catalog", "Status: Loading Kibo catalog..."));
        } else if (!c.settings.selectedFamilyIds.empty()) {
            const auto stageStr = std::to_string(snap.trackedStageCount);
            const auto activeStr = std::to_string(snap.activeFamilyNativeMarkers);
            const auto worldStr = std::to_string(snap.trackedWorldTotal);
            if (c.settings.selectedFamilyIds.size() == 1u) {
                const std::string famName =
                    !snap.trackedFamilyNames.empty() && !snap.trackedFamilyNames.front().empty()
                        ? snap.trackedFamilyNames.front()
                        : std::to_string(c.settings.selectedFamilyIds.front());
                const std::string_view args[]{famName, stageStr, activeStr, worldStr};
                DrawTextWrappedOrPlain(
                    ui, c.text.Format("status.tracking_family",
                                      "Tracking: {0} ({1} stages, {2} native markers / {3} on map)", args));
            } else {
                std::string joinedNames;
                const std::size_t previewCount =
                    (std::min)(snap.trackedFamilyNames.size(), static_cast<std::size_t>(3u));
                for (std::size_t i = 0; i < previewCount; ++i) {
                    if (i > 0u) joinedNames += ", ";
                    joinedNames += snap.trackedFamilyNames[i];
                }
                if (snap.trackedFamilyNames.size() > previewCount) {
                    joinedNames += "...";
                } else if (joinedNames.empty()) {
                    joinedNames = std::to_string(c.settings.selectedFamilyIds.size());
                }
                const auto famCountStr = std::to_string(c.settings.selectedFamilyIds.size());
                const std::string_view args[]{famCountStr, joinedNames, stageStr, activeStr, worldStr};
                DrawTextWrappedOrPlain(
                    ui, c.text.Format("status.tracking_multi",
                                      "Tracking {0} families: {1} ({2} stages, {3} native markers / {4} on map)",
                                      args));
            }

            if (ui->button(ui->user, StringView(c.text.Label("action.clear_tracking", "Clear All Tracking", "kt.clear")),
                           0.0f, 0.0f) != 0) {
                ClearSelectedFamilies(c.settings);
            }
            if (HAS_UI_FIELD(ui, same_line)) {
                ui->same_line(ui->user, 0.0f, -1.0f);
            }
            if (ui->button(ui->user, StringView(c.text.Label("action.refresh", "Refresh Now", "kt.refresh")),
                           0.0f, 0.0f) != 0) {
                c.forceRescan.store(true, std::memory_order_release);
            }
        } else {
            DrawTextWrappedOrPlain(
                ui,
                c.text.Text("status.idle",
                            "Select one or more Kibo families below to track all growth stages natively"));
            if (ui->button(ui->user, StringView(c.text.Label("action.refresh", "Refresh Now", "kt.refresh")),
                           0.0f, 0.0f) != 0) {
                c.forceRescan.store(true, std::memory_order_release);
            }
        }

        ui->separator(ui->user);

        // 2. Feature switches: Scan nearby Kibos & Auto-skip field boss cutscenes.
        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.scan_mark_nearby",
                                             "Mark nearby Kibos when using Scan", "kt.scan")),
                     &c.settings.scanMarkNearbyKibos);
        if (c.settings.scanMarkNearbyKibos != 0 && snap.scanMarkActive) {
            const auto countStr = std::to_string(snap.activeScanMarkers);
            const auto secInt = (std::max)(1, static_cast<int>(std::ceil(snap.scanRemainingSeconds)));
            const auto secStr = std::to_string(secInt);
            const std::string_view args[]{countStr, secStr};
            DrawTextWrappedOrPlain(
                ui, c.text.Format("status.scan_active",
                                  "Scan active: {0} nearby Kibos marked ({1}s remaining)", args));
        }
        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.auto_skip_boss_cutscene",
                                             "Auto-skip cutscene when triggering a field boss", "kt.bossskip")),
                     &c.settings.autoSkipFieldBossCutscene);

        ui->separator(ui->user);

        // 3. Search input & element filter bar.
        if (HAS_UI_FIELD(ui, input_text)) {
            ui->text(ui->user, StringView(c.text.Text("filter.search_label", "Search")));
            if (HAS_UI_FIELD(ui, same_line)) ui->same_line(ui->user, 0.0f, -1.0f);
            if (HAS_UI_FIELD(ui, set_next_item_width)) {
                ui->set_next_item_width(ui->user, -90.0f);
            }
            ui->input_text(ui->user, StringView("##kt.search"), c.searchBuf, sizeof(c.searchBuf),
                           CABBIRD_UI_TEXT_INPUT_V1_NONE);
            if (HAS_UI_FIELD(ui, same_line)) ui->same_line(ui->user, 0.0f, -1.0f);
            if (ui->button(ui->user, StringView(c.text.Label("action.clear_search", "Clear", "kt.clearsearch")),
                           0.0f, 0.0f) != 0) {
                c.searchBuf[0] = '\0';
            }
        }

        // Element filter buttons (All + localized elements from TDElementTypeTable).
        if (!snap.elements.empty()) {
            ui->text(ui->user, StringView(c.text.Text("filter.element_label", "Element")));
            const std::string allLabel = c.text.Label("filter.element_all", "All", "kt.elem.all");
            if (DrawSelectableButton(ui, allLabel, 0.0f, 0.0f, c.selectedElementId == 0)) {
                c.selectedElementId = 0;
            }
            constexpr int kButtonsPerRow = 6;
            int col = 1;
            for (const auto& elem : snap.elements) {
                if (HAS_UI_FIELD(ui, same_line) && col < kButtonsPerRow) {
                    ui->same_line(ui->user, 0.0f, -1.0f);
                } else {
                    col = 0;
                }
                const bool active = (c.selectedElementId == elem.id);
                const std::string label =
                    (active && !HAS_UI_FIELD(ui, button_selected) ? "[" + elem.abbr + "]" : elem.abbr) +
                    "###kt.elem." + std::to_string(elem.id);
                if (DrawSelectableButton(ui, label, 0.0f, 0.0f, active)) {
                    c.selectedElementId = active ? 0 : elem.id;
                }
                ++col;
            }
        }

        // Compact display options row.
        ui->checkbox(ui->user,
                     StringView(c.text.Label("settings.only_current_map", "Current map only", "kt.curmap")),
                     &c.settings.onlyCurrentMap);
        if (c.textures) {
            if (HAS_UI_FIELD(ui, same_line)) ui->same_line(ui->user, 0.0f, -1.0f);
            ui->checkbox(ui->user,
                         StringView(c.text.Label("settings.show_pixel_icons", "Show pixel icons", "kt.icons")),
                         &c.settings.showPixelIcons);
        }

        // Filter & sort families for display.
        const std::string_view searchView(c.searchBuf);
        std::vector<const KiboFamilyEntry*> filtered;
        filtered.reserve(snap.families.size());
        for (const auto& fam : snap.families) {
            if (c.settings.onlyCurrentMap != 0 && fam.totalWorldCount <= 0 &&
                !IsFamilySelected(c.settings, fam.familyId)) {
                continue;
            }
            if (!HasElement(fam, c.selectedElementId)) continue;
            if (!MatchesSearchTokens(fam.searchTextLower, searchView)) continue;
            filtered.push_back(&fam);
        }

        // Sort: tracked families first, then families currently present on this map, then dex order.
        std::stable_sort(filtered.begin(), filtered.end(),
                         [&](const KiboFamilyEntry* a, const KiboFamilyEntry* b) {
                             const bool aTracked = IsFamilySelected(c.settings, a->familyId);
                             const bool bTracked = IsFamilySelected(c.settings, b->familyId);
                             if (aTracked != bTracked) return aTracked;
                             const bool aPresent = (a->totalWorldCount > 0);
                             const bool bPresent = (b->totalWorldCount > 0);
                             if (aPresent != bPresent) return aPresent;
                             return a->sortOrder < b->sortOrder;
                         });

        if (snap.catalogReady) {
            const auto shownStr = std::to_string(filtered.size());
            const auto totalStr = std::to_string(snap.families.size());
            const std::string_view args[]{shownStr, totalStr};
            ui->text(ui->user, StringView(c.text.Format("list.summary", "Kibo families: {0} / {1}", args)));
        }

        ui->separator(ui->user);

        // 4. Scrollable Kibo family list: final-stage pixel sprite + other stages annotated by count only.
        if (snap.catalogReady) {
            if (filtered.empty()) {
                DrawTextWrappedOrPlain(ui, c.text.Text("list.empty", "No matching Kibo families"));
            } else if (HAS_UI_FIELD(ui, begin_child) && HAS_UI_FIELD(ui, end_child)) {
                const bool childOpen =
                    ui->begin_child(ui->user, StringView("kt.family_list"), 0.0f, 0.0f, CABBIRD_UI_CHILD_V1_NONE) != 0;
                if (childOpen) {
                    const bool useTable = HAS_UI_FIELD(ui, begin_table) && HAS_UI_FIELD(ui, end_table) &&
                                          HAS_UI_FIELD(ui, table_next_row) && HAS_UI_FIELD(ui, table_next_column);
                    const bool tableOpen =
                        useTable &&
                        ui->begin_table(ui->user, StringView("kt.family_table"), 3,
                                        CABBIRD_UI_TABLE_V1_SIZING_FIXED_FIT, 0.0f, 0.0f) != 0;

                    constexpr std::size_t kMaxIconQueuePerFrame = 64u;
                    std::size_t iconQueries = 0u;
                    for (const auto* fam : filtered) {
                        const bool isTracked = IsFamilySelected(c.settings, fam->familyId);
                        if (tableOpen) {
                            ui->table_next_row(ui->user);
                            ui->table_next_column(ui->user);
                        }

                        // Column 1: Final-stage pixel sprite only.
                        if (c.textures && c.settings.showPixelIcons != 0 && iconQueries < kMaxIconQueuePerFrame) {
                            ++iconQueries;
                            const auto resolved = c.engine.Icons().LookupOrQueue(
                                fam->finalPixelIcon, fam->finalMapIcon, c.textures);
                            if (resolved.ready && resolved.handle.id != 0u) {
                                constexpr float kBox = 44.0f;
                                float drawW = kBox;
                                float drawH = kBox;
                                if (resolved.aspect > 1.0f) {
                                    drawH = (std::max)(12.0f, kBox / resolved.aspect);
                                } else if (resolved.aspect > 0.01f && resolved.aspect < 1.0f) {
                                    drawW = (std::max)(12.0f, kBox * resolved.aspect);
                                }
                                static_cast<void>(c.textures->draw(c.textures->user, resolved.handle, drawW, drawH,
                                                                   0xFFFFFFFFu));
                            } else {
                                ui->text(ui->user, StringView("..."));
                            }
                        } else {
                            ui->text(ui->user, StringView("-"));
                        }

                        // Column 2: Family title, element badge, and other-stage count annotation.
                        if (tableOpen) {
                            ui->table_next_column(ui->user);
                        } else if (HAS_UI_FIELD(ui, same_line)) {
                            ui->same_line(ui->user, 0.0f, -1.0f);
                        }

                        std::string titleLine = fam->displayName;
                        if (!fam->elementLabel.empty()) {
                            titleLine += " [" + fam->elementLabel + "]";
                        }
                        ui->text(ui->user, StringView(titleLine));

                        if (fam->otherStagesCount > 0) {
                            const auto otherStagesStr = std::to_string(fam->otherStagesCount);
                            const auto totalWorldStr = std::to_string(fam->totalWorldCount);
                            const auto finalWorldStr = std::to_string(fam->finalWorldCount);
                            const auto otherWorldStr = std::to_string(fam->otherStagesWorldCount);
                            const std::string_view args[]{otherStagesStr, totalWorldStr, finalWorldStr, otherWorldStr};
                            ui->text(ui->user,
                                     StringView(c.text.Format(
                                         "list.stages_multi",
                                         "+{0} other stages | Map: {1} (final {2}, other {3})", args)));
                        } else {
                            const auto totalWorldStr = std::to_string(fam->totalWorldCount);
                            const std::string_view args[]{totalWorldStr};
                            ui->text(ui->user,
                                     StringView(c.text.Format("list.stages_single",
                                                              "Single stage | Map: {0}", args)));
                        }

                        // Column 3: Track / Tracking toggle button.
                        if (tableOpen) {
                            ui->table_next_column(ui->user);
                        } else if (HAS_UI_FIELD(ui, same_line)) {
                            ui->same_line(ui->user, 0.0f, -1.0f);
                        }

                        const std::string btnId = "kt.trk." + std::to_string(fam->familyId);
                        const std::string btnLabel =
                            isTracked ? c.text.Label("action.tracking", "Tracking", btnId)
                                      : c.text.Label("action.track", "Track", btnId);
                        const bool canToggle =
                            isTracked || c.settings.selectedFamilyIds.size() < kMaxTrackedFamilies;
                        if (DrawSelectableButton(ui, btnLabel, 0.0f, 0.0f, isTracked, canToggle)) {
                            ToggleFamilySelected(c.settings, fam->familyId);
                        }
                    }

                    if (tableOpen) {
                        ui->end_table(ui->user);
                    }
                }
                ui->end_child(ui->user);
            }
        }

        Sanitize(c.settings);
        if (c.settings != before) {
            c.forceRescan.store(true, std::memory_order_release);
            static_cast<void>(c.store.QueueSave(c.settings));
        }
    } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor)) {
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0u, {nullptr, 0u}};
    }
    *descriptor = {sizeof(*descriptor),
                   CABBIRD_PLUGIN_API_V1_MAJOR,
                   CABBIRD_PLUGIN_API_V1_MINOR,
                   StringView(plugin_metadata::id),
                   StringView(plugin_metadata::name),
                   StringView(plugin_metadata::author),
                   StringView(plugin_metadata::version),
                   Load,
                   Start,
                   Stop,
                   Unload,
                   Update,
                   Draw};
    return Ok();
}
