#pragma once

#include "icon_loader.hpp"
#include "il2cpp_runtime.hpp"
#include "settings.hpp"

#include <cabbird/sdk/services/unity.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace kibo_tracing {

struct ElementEntry {
    std::int32_t id{};
    std::string name;
    std::string abbr;
};

struct KiboStageEntry {
    std::int32_t petId{};
    std::int32_t petStage{};
    std::string name;
    std::string pixelIcon;
    std::string mapIcon;
    std::int32_t worldCount{};
};

struct KiboFamilyEntry {
    std::int32_t familyId{};
    std::int32_t sortOrder{};
    std::string displayName;
    std::string groupName;
    std::string finalPixelIcon;
    std::string finalMapIcon;
    std::vector<std::int32_t> elementIds;
    std::string elementLabel;
    std::vector<KiboStageEntry> stages;
    std::string searchTextLower;
    std::int32_t totalWorldCount{};
    std::int32_t finalWorldCount{};
    std::int32_t otherStagesCount{};
    std::int32_t otherStagesWorldCount{};
};

struct UiSnapshot {
    bool worldReady{};
    bool catalogReady{};
    std::int32_t currentWorldId{};
    std::vector<std::int32_t> trackedFamilyIds;
    std::vector<std::string> trackedFamilyNames;
    std::int32_t trackedStageCount{};
    std::int32_t trackedWorldTotal{};
    std::int32_t activeFamilyNativeMarkers{};
    bool scanMarkActive{};
    std::int32_t activeScanMarkers{};
    float scanRemainingSeconds{};
    std::uint64_t revision{};
    std::vector<ElementEntry> elements;
    std::vector<KiboFamilyEntry> families;
};

inline std::string ToLowerAsciiUtf8(std::string_view input) {
    std::string out(input);
    for (char& ch : out) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return out;
}

class KiboEngine final {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr std::int32_t kFamilyParamTag = 0x4B545243; // 'KTRC'
    static constexpr std::int32_t kScanParamTag = 0x4B545343;   // 'KTSC'
    static constexpr std::int32_t kFamilyIdBase = 9500000;
    static constexpr std::int32_t kScanIdBase = 9510000;
    static constexpr std::int32_t kIdSpan = 9000;
    static constexpr std::int32_t kSyntheticFamilyOffset = 10000000;

    PixelIconCache& Icons() noexcept { return iconCache_; }

    // Render-domain safe. Copies snapshot under mutex without touching IL2CPP.
    UiSnapshot SnapshotUi() const {
        std::scoped_lock lock(snapshotMutex_);
        return uiSnapshot_;
    }

    void NotifyPlayerUnavailable() noexcept {
        std::scoped_lock lock(snapshotMutex_);
        uiSnapshot_.worldReady = false;
        uiSnapshot_.activeFamilyNativeMarkers = 0;
        uiSnapshot_.scanMarkActive = false;
        uiSnapshot_.activeScanMarkers = 0;
        uiSnapshot_.scanRemainingSeconds = 0.0f;
    }

    // Game-domain tick (strictly inside with_runtime_v2).
    void Tick(const CabbirdIl2CppApiV2& api, const CabbirdUnityPlayerSnapshotV1& playerSnap,
              const Settings& settings, const CabbirdTextureServiceV1* textures,
              bool forceRescan, std::string& warningOut) noexcept {
        try {
            rt::Runtime r(api, &cache_);
            const auto now = Clock::now();

            SceneInfo scene{};
            if (!CheckWorldReady(r, scene)) {
                HandleSceneExit(r);
                PublishStatusOnly(false, 0, settings, now);
                return;
            }

            if (scene.worldId != currentWorldId_) {
                if (currentWorldId_ != 0) {
                    RestoreSuppressedBossGroups(r);
                    ClearOwnedNativeMarkers(r);
                    HideAllScanHuds(r);
                    iconCache_.OnSceneChange(r);
                }
                currentWorldId_ = scene.worldId;
                lastWorldScan_ = TimePoint{};
                lastBossGroupScan_ = TimePoint{};
                lastStorySkipAttempt_ = TimePoint{};
                lastSkippedStoryId_ = 0;
                suppressedBossGroupUuids_.clear();
                hasSyncedSelection_ = false;
                lastSelectedFamilyIds_.clear();
                scanTargets_.clear();
                scanActive_ = false;
                wasScanPlaying_ = false;
                resolvedExploreNodeType_.reset();
                forceRescan = true;
            }

            // Handle field boss battle-start cutscene auto-skip on every open-world tick.
            TickFieldBossCutsceneSkip(r, settings, now);

            if (!catalogBuilt_) {
                if (now >= nextCatalogAttempt_) {
                    nextCatalogAttempt_ = now + std::chrono::seconds(2);
                    BuildCatalog(r);
                    if (catalogBuilt_) {
                        forceRescan = true;
                    }
                }
            }

            if (!catalogBuilt_) {
                PublishStatusOnly(true, scene.worldId, settings, now);
                return;
            }

            // Advance one async pixel icon upload per game tick.
            if (settings.showPixelIcons != 0 && textures) {
                iconCache_.Tick(r, textures);
            }

            // Detect in-game Scan activation immediately on the same frame.
            bool scanJustTriggered = false;
            float scanRange = 80.0f;
            float scanMarkTime = 12.0f;
            PollScanState(r, settings, now, scanJustTriggered, scanRange, scanMarkTime);

            const bool selectionChanged =
                (!hasSyncedSelection_ || settings.selectedFamilyIds != lastSelectedFamilyIds_);
            const bool maxMarkersChanged = (settings.maxNativeMarkers != lastMaxMarkers_ ||
                                            settings.scanMaxMarkers != lastScanMaxMarkers_);
            const bool needWorldScan =
                forceRescan || scanJustTriggered || selectionChanged || maxMarkersChanged ||
                (now - lastWorldScan_) >= std::chrono::milliseconds(400);

            if (needWorldScan) {
                std::vector<LiveMonsterRef> liveRefs;
                ScanWorldKibos(r, scene, liveRefs);
                lastWorldScan_ = now;

                if (scanJustTriggered && settings.scanMarkNearbyKibos != 0) {
                    TriggerNearbyScanMarks(r, playerSnap.position, scanRange, scanMarkTime,
                                           settings.scanMaxMarkers, liveRefs, now);
                } else if (scanActive_) {
                    RefreshActiveScanTargets(r, settings, now);
                }

                ReconcileNativeExploreTargets(r, scene.worldId, playerSnap.position, settings, now);
                hasSyncedSelection_ = true;
                lastSelectedFamilyIds_ = settings.selectedFamilyIds;
                lastMaxMarkers_ = settings.maxNativeMarkers;
                lastScanMaxMarkers_ = settings.scanMaxMarkers;
                PublishFullSnapshot(true, scene.worldId, settings, now);
            } else if (scanActive_) {
                if (now >= scanExpireAt_ || settings.scanMarkNearbyKibos == 0) {
                    ClearScanMarks(r);
                    ReconcileNativeExploreTargets(r, scene.worldId, playerSnap.position, settings, now);
                    PublishFullSnapshot(true, scene.worldId, settings, now);
                } else {
                    PublishScanCountdown(now);
                }
            }
        } catch (const std::exception& e) {
            warningOut = e.what();
        } catch (...) {
            warningOut = "Unexpected error during Kibo Tracing tick";
        }
    }

    // Lightweight Game-domain fallback when player snapshot is temporarily unavailable during a cutscene.
    void TickBossCutsceneSkipFallback(const CabbirdIl2CppApiV2& api, const Settings& settings) noexcept {
        if (settings.autoSkipFieldBossCutscene == 0) return;
        try {
            rt::Runtime r(api, &cache_);
            if (!IsOpenWorldActive(r)) return;
            TickFieldBossCutsceneSkip(r, settings, Clock::now());
        } catch (...) {}
    }

    // Game-domain cleanup (called from OnGameStopCleanup).
    void CleanupGame(const CabbirdIl2CppApiV2& api) noexcept {
        try {
            rt::Runtime r(api, &cache_);
            RestoreSuppressedBossGroups(r);
            HideAllScanHuds(r);
            ClearOwnedNativeMarkers(r);
            iconCache_.CleanupUnity(r);
        } catch (...) {}
        ResetRuntimeState();
    }

    // Lifecycle-domain fallback cleanup if Game stop cleanup did not run.
    void ReleaseFallbackHandles(const CabbirdIl2CppServiceV2* il2cpp,
                                const CabbirdTextureServiceV1* textures) noexcept {
        if (!activeScanHuds_.empty() && il2cpp && il2cpp->release_handles) {
            std::vector<CabbirdIl2CppGCHandleV1> handles;
            handles.reserve(activeScanHuds_.size());
            for (auto& h : activeScanHuds_) {
                if (h.entityHandleGc) handles.push_back(std::exchange(h.entityHandleGc, nullptr));
            }
            if (!handles.empty()) {
                static_cast<void>(il2cpp->release_handles(il2cpp->user, handles.data(), handles.size()));
            }
        }
        activeScanHuds_.clear();
        iconCache_.ReleaseFallbackGcHandles(il2cpp);
        iconCache_.ReleaseAllTextures(textures);
        ResetRuntimeState();
    }

private:
    static constexpr std::string_view kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr std::string_view kMapService = "Azur.Gameplay.World.Service.Map.MapService";
    static constexpr std::string_view kWorldMapMgr = "Azur.Gameplay.World.WorldMapMgr";
    static constexpr std::string_view kObjectKind = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
    static constexpr std::string_view kIdsList = "System.Collections.Generic.List<System.Int32>";
    static constexpr std::string_view kMapStore = "Lens.Gameplay.UI.MapStore";
    static constexpr std::string_view kNodeTargetInfo = "Lens.Gameplay.UI.NodeTargetInfo";
    static constexpr std::string_view kNodeTargetList = "System.Collections.Generic.List<Lens.Gameplay.UI.NodeTargetInfo>";
    static constexpr std::string_view kMapSieving = "Azur.Gameplay.MapManager.mapSievingType";
    static constexpr std::string_view kMapStoreEventEnum = "Lens.Gameplay.UI.EMapStoreEvent";
    static constexpr std::string_view kScanManager = "Lens.Gameplay.Modules.Azur.ScanManager";
    static constexpr std::string_view kEntityHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    static constexpr std::string_view kWorldEntity = "Lens.Gameplay.Modules.BigWorld.WorldEntity";
    static constexpr std::string_view kMonsterEntity = "Lens.Gameplay.Modules.BigWorld.MonsterEntity";
    static constexpr std::string_view kMonsterData = "Lens.Gameplay.Modules.BigWorld.MonsterData";
    static constexpr std::string_view kEnemyUnit = "Lens.Gameplay.Modules.Azur.EnemyUnit";
    static constexpr std::string_view kEnemyGroupUnit = "Lens.Gameplay.Modules.Azur.EnemyGroupUnit";
    static constexpr std::string_view kEnemyGroupManager = "Lens.Gameplay.Modules.Azur.EnemyGroupManager";
    static constexpr std::string_view kEnemyState = "Lens.Gameplay.Modules.Azur.EEnemyUnitStateType";
    static constexpr std::string_view kWorldEnemyState = "Lens.Gameplay.Modules.Azur.EWorldEnemyState";
    static constexpr std::string_view kEnemyGroupType = "Lens.Gameplay.Modules.Azur.EEnemyGroupType";
    static constexpr std::string_view kFightObjType = "Protocal.Cs.FightObjType";
    static constexpr std::string_view kWorldEnemyGroupRow = "Azur.Gameplay.Table.TDWorldEnemyGroup";
    static constexpr std::string_view kStoryManager = "Lens.Gameplay.Story.StoryManager";
    static constexpr std::string_view kStoryState = "Lens.Gameplay.Story.EStoryState";
    static constexpr std::string_view kStoryType = "Lens.Gameplay.Story.StoryType";
    static constexpr std::string_view kPageStory = "Azur.Gameplay.UI.PageStory";
    static constexpr std::string_view kGroupSync = "Azur.Gameplay.World.Service.Map.EnemyGroupSync";
    static constexpr std::string_view kRandomSync = "Azur.Gameplay.World.Service.Map.RandomEnemyGroupSync";
    static constexpr std::string_view kObjectServerData = "Azur.Gameplay.World.Service.Map.ObjectServerData";

    struct EnemyGroupTimelineInfo {
        std::int32_t battleStartTimeline{};
        std::int32_t enemyGroupType{};
    };

    struct SceneInfo {
        std::int32_t worldId{};
        rt::Object* mapService{};
        rt::Object* worldMapMgr{};
    };

    struct WorldKiboInstance {
        std::uint64_t stableKey{};
        std::int32_t worldMapId{};
        std::int32_t entityId{};
        std::int32_t petId{};
        std::int32_t familyId{};
        std::size_t familyIdx{};
        std::size_t stageIdx{};
        rt::Vec3 pos{};
        bool isLive{};
        bool pinRepresentative{true};
    };

    // Valid strictly during a single ScanWorldKibos call (never persisted).
    struct LiveMonsterRef {
        std::size_t instanceIdx{};
        rt::Object* entityHandle{};
    };

    struct ActiveScanHud {
        std::int32_t entityId{};
        CabbirdIl2CppGCHandleV1 entityHandleGc{};
    };

    struct DesiredMarker {
        std::uint64_t stableKey{};
        std::int32_t nodeId{};
        std::int32_t paramTag{};
        std::int32_t worldMapId{};
        std::int32_t petId{};
        rt::Vec3 pos{};
        std::string icon;
        std::string name;
        std::string desc;
        bool isLive{};
    };

    struct PetRaw {
        std::int32_t id{};
        std::int32_t petStage{};
        std::int32_t speciesId{};
        std::int32_t iconographyShow{};
        std::int32_t iconographyNum{};
        bool isCatch{};
        std::string name;
        std::string pixelIcon;
        std::string mapIcon;
        std::vector<std::int32_t> elements;
    };

    struct RankRaw {
        std::int32_t petId{};
        std::int32_t petGroup{};
        std::int32_t nextPetId{};
        std::string groupName;
    };

    void ResetRuntimeState() noexcept {
        cache_.Clear();
        currentWorldId_ = 0;
        hasSyncedSelection_ = false;
        lastSelectedFamilyIds_.clear();
        lastMaxMarkers_ = -1;
        lastScanMaxMarkers_ = -1;
        lastWorldScan_ = TimePoint{};
        lastBossGroupScan_ = TimePoint{};
        lastStorySkipAttempt_ = TimePoint{};
        lastSkippedStoryId_ = 0;
        suppressedBossGroupUuids_.clear();
        resolvedExploreNodeType_.reset();
        wasScanPlaying_ = false;
        scanActive_ = false;
        scanTargets_.clear();
        worldInstances_.clear();
        keyToFamilyNodeId_.clear();
        keyToScanNodeId_.clear();
        activeFamilyMarkerCount_ = 0;
        activeScanMarkerCount_ = 0;
        nextFamilySlot_ = 0;
        nextScanSlot_ = 0;
    }

    void HandleSceneExit(rt::Runtime& r) noexcept {
        if (currentWorldId_ != 0) {
            try {
                RestoreSuppressedBossGroups(r);
                HideAllScanHuds(r);
                ClearOwnedNativeMarkers(r);
                iconCache_.OnSceneChange(r);
            } catch (...) {}
            currentWorldId_ = 0;
            hasSyncedSelection_ = false;
            lastSelectedFamilyIds_.clear();
            lastBossGroupScan_ = TimePoint{};
            lastStorySkipAttempt_ = TimePoint{};
            lastSkippedStoryId_ = 0;
            suppressedBossGroupUuids_.clear();
            scanActive_ = false;
            wasScanPlaying_ = false;
            scanTargets_.clear();
            worldInstances_.clear();
            activeFamilyMarkerCount_ = 0;
            activeScanMarkerCount_ = 0;
        }
    }

    bool IsOpenWorldActive(rt::Runtime& r) {
        if (const auto* inLoading = r.TryMethod("Azur.Gameplay.Flows.GameFlow", "get_inLoading",
                                                "System.Boolean", {}, true)) {
            if (r.Value<bool>(r.Invoke(inLoading, nullptr))) return false;
        }
        auto* world = r.Invoke(r.Method(kWorld, "get_Instance", kWorld, {}, true));
        if (!world || !r.Value<bool>(r.Invoke(r.Method(kWorld, "get_inGame", "System.Boolean"), world))) {
            return false;
        }
        auto* proxy = r.Invoke(r.Method(kWorld, "get_proxyCenter", "Azur.Gameplay.World.Proxy.ProxyManager", {}, true));
        if (!proxy || !r.Value<bool>(r.Invoke(r.Method(r.ClassOf(proxy), "get_worldStarted", "System.Boolean"), proxy))) {
            return false;
        }
        constexpr std::string_view kWorldType = "Azur.Gameplay.World.Proxy.EWorldType";
        const auto curType = r.Value<std::int32_t>(
            r.Invoke(r.Method(r.ClassOf(proxy), "get_curWorldType", kWorldType), proxy), kWorldType);
        return curType == r.Enum(kWorldType, "World");
    }

    bool CheckWorldReady(rt::Runtime& r, SceneInfo& out) {
        if (const auto* inLoading = r.TryMethod("Azur.Gameplay.Flows.GameFlow", "get_inLoading",
                                                "System.Boolean", {}, true)) {
            if (r.Value<bool>(r.Invoke(inLoading, nullptr))) return false;
        }
        auto* world = r.Invoke(r.Method(kWorld, "get_Instance", kWorld, {}, true));
        if (!world || !r.Value<bool>(r.Invoke(r.Method(kWorld, "get_inGame", "System.Boolean"), world))) {
            return false;
        }
        auto* proxy = r.Invoke(r.Method(kWorld, "get_proxyCenter", "Azur.Gameplay.World.Proxy.ProxyManager", {}, true));
        if (!proxy || !r.Value<bool>(r.Invoke(r.Method(r.ClassOf(proxy), "get_worldStarted", "System.Boolean"), proxy))) {
            return false;
        }
        constexpr std::string_view kWorldType = "Azur.Gameplay.World.Proxy.EWorldType";
        const auto curType = r.Value<std::int32_t>(
            r.Invoke(r.Method(r.ClassOf(proxy), "get_curWorldType", kWorldType), proxy), kWorldType);
        if (curType != r.Enum(kWorldType, "World")) return false;

        auto* service = r.Invoke(r.Method(kWorld, "get_service", "Azur.Gameplay.World.Service.SceneService", {}, true));
        if (!service || !r.Value<bool>(r.Invoke(r.Method(r.ClassOf(service), "get_inScene", "System.Boolean"), service))) {
            return false;
        }
        auto* mapSvc = r.Ref(service, "map", kMapService);
        if (!mapSvc || !r.Value<bool>(r.Invoke(r.Method(r.ClassOf(mapSvc), "get_IsScenePrepared", "System.Boolean"), mapSvc))) {
            return false;
        }
        if (!r.Value<bool>(r.Invoke(r.Method("Azur.Gameplay.Core.Table.TableMgr", "TableLoadReady",
                                             "System.Boolean", {}, true)))) {
            return false;
        }
        const auto worldId = r.Value<std::int32_t>(r.Invoke(r.Method(kWorld, "get_CurWorldId", "System.Int32"), world));
        if (worldId <= 0) return false;
        auto* worldMapMgr = r.Invoke(r.Method(kWorld, "get_WorldMapMgr", kWorldMapMgr, {}, true));
        out = {worldId, mapSvc, worldMapMgr};
        return true;
    }

    void BuildCatalog(rt::Runtime& r) {
        // 1. Read elements from TDElementTypeTable.
        std::map<std::int32_t, ElementEntry> elementMap;
        for (const auto elemId : r.TableIds("Azur.Gameplay.Table.TDElementTypeTable", 256u)) {
            if (elemId <= 0) continue;
            try {
                auto* row =
                    r.TableRow("Azur.Gameplay.Table.TDElementTypeTable", "Azur.Gameplay.Table.TDElementType", elemId);
                if (!row) continue;
                if (r.Value<std::int32_t>(r.Invoke(r.Method(r.ClassOf(row), "get_id", "System.Int32"), row)) != elemId) {
                    continue;
                }
                auto name = r.ReadLangString(row, "get_name");
                auto abbr = r.ReadLangString(row, "get_abbrName");
                if (name.empty()) name = abbr;
                if (abbr.empty()) abbr = name;
                if (name.empty()) continue;
                elementMap.emplace(elemId, ElementEntry{elemId, std::move(name), std::move(abbr)});
            } catch (...) {}
        }

        // 2. Scan TDEnemyTable to cache catchable enemyId -> petId mapping.
        enemyIdToPetId_.clear();
        std::unordered_set<std::int32_t> catchablePetIds;
        for (const auto enemyId : r.TableIds("Azur.Gameplay.Table.TDEnemyTable", 100000u)) {
            if (enemyId <= 0) continue;
            try {
                auto* row = r.TableRow("Azur.Gameplay.Table.TDEnemyTable", "Azur.Gameplay.Table.TDEnemy", enemyId);
                if (!row) continue;
                auto* cls = r.ClassOf(row);
                if (r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_id", "System.Int32"), row)) != enemyId) continue;
                if (!r.Value<bool>(r.Invoke(r.Method(cls, "CanCatchPet", "System.Boolean"), row))) {
                    enemyIdToPetId_[enemyId] = 0;
                    continue;
                }
                std::int32_t petId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "GetBasePetId", "System.Int32"), row));
                if (petId <= 0) {
                    petId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_petId", "System.Int32"), row));
                }
                enemyIdToPetId_[enemyId] = petId > 0 ? petId : 0;
                if (petId > 0) catchablePetIds.insert(petId);
            } catch (...) {}
        }

        // 3. Read evolution/family links from TDPetRankTable.
        std::unordered_map<std::int32_t, RankRaw> rankByPetId;
        for (const auto key : r.TableIds("Azur.Gameplay.Table.TDPetRankTable", 50000u)) {
            if (key <= 0) continue;
            try {
                auto* row = r.TableRow("Azur.Gameplay.Table.TDPetRankTable", "Azur.Gameplay.Table.TDPetRank", key);
                if (!row) continue;
                auto* cls = r.ClassOf(row);
                const auto petId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_petId", "System.Int32"), row));
                if (petId <= 0) continue;
                RankRaw raw{};
                raw.petId = petId;
                raw.petGroup = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_petGroup", "System.Int32"), row));
                raw.nextPetId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_nextPetId", "System.Int32"), row));
                raw.groupName = r.ReadLangString(row, "get_petGroupName");
                rankByPetId.emplace(petId, std::move(raw));
            } catch (...) {}
        }

        // 4. Read all pets from TDPetTable.
        std::unordered_map<std::int32_t, PetRaw> petsById;
        for (const auto petId : r.TableIds("Azur.Gameplay.Table.TDPetTable", 50000u)) {
            if (petId <= 0) continue;
            try {
                auto* row = r.TableRow("Azur.Gameplay.Table.TDPetTable", "Azur.Gameplay.Table.TDPet", petId);
                if (!row) continue;
                auto* cls = r.ClassOf(row);
                if (r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_id", "System.Int32"), row)) != petId) continue;

                PetRaw p{};
                p.id = petId;
                p.name = r.ReadLangString(row, "get_name");
                if (p.name.empty()) continue;

                p.petStage = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_petStage", "System.Int32"), row));
                p.speciesId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_speciesId", "System.Int32"), row));
                p.iconographyShow = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_iconographyshow", "System.Int32"), row));
                p.iconographyNum = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_iconographyNum", "System.Int32"), row));
                p.isCatch = r.Value<bool>(r.Invoke(r.Method(cls, "get_isCatch", "System.Boolean"), row));

                if (auto* elemList = r.Invoke(r.Method(cls, "get_element", kIdsList), row)) {
                    for (const auto e : r.CopyIntList(elemList, 16u)) {
                        if (e > 0) p.elements.push_back(e);
                    }
                }

                std::int32_t normalSpecial = 0;
                if (const auto* getPx = r.TryMethod(cls, "GetPetPixelIcon", "System.String", {"System.Int32"})) {
                    if (auto* s = r.Invoke(getPx, row, {&normalSpecial})) {
                        p.pixelIcon = r.View().ReadString(s, 512u).value_or(std::string{});
                    }
                }
                if (p.pixelIcon.empty()) {
                    p.pixelIcon = r.ReadStringArrayFirst(row, "get_petPixelIcon");
                }
                if (const auto* getIc = r.TryMethod(cls, "GetPetIcon", "System.String", {"System.Int32"})) {
                    if (auto* s = r.Invoke(getIc, row, {&normalSpecial})) {
                        p.mapIcon = r.View().ReadString(s, 512u).value_or(std::string{});
                    }
                }
                if (p.mapIcon.empty()) {
                    p.mapIcon = r.ReadStringArrayFirst(row, "get_petIcon");
                }
                if (p.pixelIcon.empty()) p.pixelIcon = p.mapIcon;
                if (p.mapIcon.empty()) p.mapIcon = p.pixelIcon;

                petsById.emplace(petId, std::move(p));
            } catch (...) {}
        }

        if (petsById.empty()) return;

        // 5. Union-Find to group all evolution stages cleanly into Kibo families.
        std::unordered_map<std::int32_t, std::int32_t> parent;
        auto findRoot = [&](std::int32_t x) -> std::int32_t {
            if (!parent.contains(x)) parent[x] = x;
            std::int32_t root = x;
            while (parent[root] != root) root = parent[root];
            while (parent[x] != root) {
                auto next = parent[x];
                parent[x] = root;
                x = next;
            }
            return root;
        };
        auto unite = [&](std::int32_t a, std::int32_t b) {
            if (a <= 0 || b <= 0) return;
            const auto ra = findRoot(a);
            const auto rb = findRoot(b);
            if (ra != rb) parent[rb] = ra;
        };

        std::unordered_map<std::int32_t, std::int32_t> firstPetByGroup;
        for (const auto& [petId, rank] : rankByPetId) {
            if (!petsById.contains(petId)) continue;
            findRoot(petId);
            if (rank.petGroup > 0) {
                auto [it, inserted] = firstPetByGroup.emplace(rank.petGroup, petId);
                if (!inserted) unite(it->second, petId);
            }
            if (rank.nextPetId > 0 && rank.nextPetId != petId && petsById.contains(rank.nextPetId)) {
                unite(petId, rank.nextPetId);
            }
        }
        for (const auto& kv : petsById) {
            findRoot(kv.first);
        }

        std::unordered_map<std::int32_t, std::vector<std::int32_t>> components;
        for (const auto& kv : petsById) {
            components[findRoot(kv.first)].push_back(kv.first);
        }

        // 6. Build KiboFamilyEntry list.
        families_.clear();
        petIdToFamilyIdx_.clear();
        petIdToStageIdx_.clear();
        std::set<std::int32_t> usedElementIds;

        for (auto& compKv : components) {
            auto& memberIds = compKv.second;
            bool keepFamily = false;
            std::int32_t chosenGroupId = 0;
            std::string chosenGroupName;

            for (const auto pid : memberIds) {
                const auto& pet = petsById[pid];
                if (pet.iconographyShow > 0 || pet.isCatch || catchablePetIds.contains(pid)) {
                    keepFamily = true;
                }
                if (auto it = rankByPetId.find(pid); it != rankByPetId.end()) {
                    if (it->second.petGroup > 0 && (chosenGroupId == 0 || it->second.petGroup < chosenGroupId)) {
                        chosenGroupId = it->second.petGroup;
                    }
                    if (chosenGroupName.empty() && !it->second.groupName.empty()) {
                        chosenGroupName = it->second.groupName;
                    }
                }
            }
            if (!keepFamily) continue;

            // Order stages along the evolution chain (nextPetId), fallback by petStage then petId.
            std::unordered_set<std::int32_t> memberSet(memberIds.begin(), memberIds.end());
            std::unordered_map<std::int32_t, std::int32_t> inDegree;
            for (const auto pid : memberIds) inDegree[pid] = 0;
            for (const auto pid : memberIds) {
                if (auto it = rankByPetId.find(pid); it != rankByPetId.end()) {
                    const auto next = it->second.nextPetId;
                    if (next > 0 && next != pid && memberSet.contains(next)) {
                        inDegree[next]++;
                    }
                }
            }

            std::vector<std::int32_t> orderedIds;
            orderedIds.reserve(memberIds.size());
            std::unordered_set<std::int32_t> visited;

            auto stageSort = [&](std::int32_t a, std::int32_t b) {
                const auto& pa = petsById[a];
                const auto& pb = petsById[b];
                if (pa.petStage != pb.petStage) return pa.petStage < pb.petStage;
                return pa.id < pb.id;
            };

            std::vector<std::int32_t> roots;
            for (const auto pid : memberIds) {
                if (inDegree[pid] == 0) roots.push_back(pid);
            }
            std::sort(roots.begin(), roots.end(), stageSort);
            for (auto curr : roots) {
                while (curr > 0 && memberSet.contains(curr) && !visited.contains(curr)) {
                    visited.insert(curr);
                    orderedIds.push_back(curr);
                    auto it = rankByPetId.find(curr);
                    curr = (it != rankByPetId.end()) ? it->second.nextPetId : 0;
                }
            }
            if (orderedIds.size() < memberIds.size()) {
                std::vector<std::int32_t> rest;
                for (const auto pid : memberIds) {
                    if (!visited.contains(pid)) rest.push_back(pid);
                }
                std::sort(rest.begin(), rest.end(), stageSort);
                for (const auto pid : rest) orderedIds.push_back(pid);
            }
            if (orderedIds.empty()) continue;

            KiboFamilyEntry fam{};
            fam.familyId = chosenGroupId > 0 ? chosenGroupId : (kSyntheticFamilyOffset + orderedIds.front());
            fam.groupName = chosenGroupName;

            std::set<std::int32_t> famElems;
            std::int32_t minIconNum = 0;
            std::string searchBuf;

            for (const auto pid : orderedIds) {
                const auto& p = petsById[pid];
                if (p.iconographyNum > 0 && (minIconNum == 0 || p.iconographyNum < minIconNum)) {
                    minIconNum = p.iconographyNum;
                }
                KiboStageEntry st{};
                st.petId = p.id;
                st.petStage = p.petStage;
                st.name = p.name;
                st.pixelIcon = p.pixelIcon;
                st.mapIcon = p.mapIcon;
                fam.stages.push_back(std::move(st));

                for (const auto eid : p.elements) {
                    if (elementMap.contains(eid)) {
                        famElems.insert(eid);
                        usedElementIds.insert(eid);
                    }
                }
                if (!searchBuf.empty()) searchBuf += ' ';
                searchBuf += p.name;
                searchBuf += ' ';
                searchBuf += std::to_string(p.id);
            }

            const auto& finalStage = fam.stages.back();
            fam.displayName = finalStage.name;
            fam.finalPixelIcon = finalStage.pixelIcon;
            fam.finalMapIcon = finalStage.mapIcon;
            fam.sortOrder = minIconNum > 0 ? minIconNum : (kSyntheticFamilyOffset + orderedIds.front());
            fam.otherStagesCount = static_cast<std::int32_t>(fam.stages.size()) - 1;

            for (const auto eid : famElems) {
                fam.elementIds.push_back(eid);
                if (!fam.elementLabel.empty()) fam.elementLabel += "/";
                fam.elementLabel += elementMap[eid].abbr;
                searchBuf += ' ';
                searchBuf += elementMap[eid].name;
                searchBuf += ' ';
                searchBuf += elementMap[eid].abbr;
            }
            if (!fam.groupName.empty()) {
                searchBuf += ' ';
                searchBuf += fam.groupName;
            }
            fam.searchTextLower = ToLowerAsciiUtf8(searchBuf);
            families_.push_back(std::move(fam));
        }

        std::sort(families_.begin(), families_.end(), [](const KiboFamilyEntry& a, const KiboFamilyEntry& b) {
            if (a.sortOrder != b.sortOrder) return a.sortOrder < b.sortOrder;
            return a.familyId < b.familyId;
        });

        for (std::size_t fi = 0; fi < families_.size(); ++fi) {
            familyIdToIdx_[families_[fi].familyId] = fi;
            for (std::size_t si = 0; si < families_[fi].stages.size(); ++si) {
                const auto pid = families_[fi].stages[si].petId;
                petIdToFamilyIdx_[pid] = fi;
                petIdToStageIdx_[pid] = si;
            }
        }

        elements_.clear();
        for (const auto eid : usedElementIds) {
            elements_.push_back(elementMap[eid]);
        }
        std::sort(elements_.begin(), elements_.end(),
                  [](const ElementEntry& a, const ElementEntry& b) { return a.id < b.id; });

        BuildBossTimelineCatalog(r);
        catalogBuilt_ = !families_.empty();
    }

    void BuildBossTimelineCatalog(rt::Runtime& r) noexcept {
        enemyGroupTimelineById_.clear();
        bossBattleStartStoryIds_.clear();
        try {
            const auto bossType = r.TryEnum(kEnemyGroupType, "Boss").value_or(1);
            for (const auto groupId : r.TableIds("Azur.Gameplay.Table.TDWorldEnemyGroupTable", 50000u)) {
                if (groupId <= 0) continue;
                try {
                    auto* row = r.TableRow("Azur.Gameplay.Table.TDWorldEnemyGroupTable", kWorldEnemyGroupRow, groupId);
                    if (!row) continue;
                    auto* cls = r.ClassOf(row);
                    if (r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_id", "System.Int32"), row)) != groupId) {
                        continue;
                    }
                    const auto* getTl = r.TryMethod(cls, "get_battleStartTimeline", "System.Int32");
                    if (!getTl) break;
                    const auto tlId = r.Value<std::int32_t>(r.Invoke(getTl, row));
                    if (tlId <= 0) continue;
                    std::int32_t groupType = 0;
                    if (const auto* getType = r.TryMethod(cls, "get_enemyGroupType", "System.Int32")) {
                        groupType = r.Value<std::int32_t>(r.Invoke(getType, row));
                    }
                    enemyGroupTimelineById_[groupId] = {tlId, groupType};
                    if (groupType == bossType) {
                        bossBattleStartStoryIds_.insert(tlId);
                    }
                } catch (...) {}
            }
        } catch (...) {}
    }

    std::int32_t ResolveEnemyPetId(rt::Runtime& r, std::int32_t enemyId) {
        if (enemyId <= 0) return 0;
        if (auto it = enemyIdToPetId_.find(enemyId); it != enemyIdToPetId_.end()) {
            return it->second;
        }
        std::int32_t petId = 0;
        if (auto* row = r.TableRow("Azur.Gameplay.Table.TDEnemyTable", "Azur.Gameplay.Table.TDEnemy", enemyId)) {
            auto* cls = r.ClassOf(row);
            if (r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_id", "System.Int32"), row)) == enemyId &&
                r.Value<bool>(r.Invoke(r.Method(cls, "CanCatchPet", "System.Boolean"), row))) {
                petId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "GetBasePetId", "System.Int32"), row));
                if (petId <= 0) {
                    petId = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_petId", "System.Int32"), row));
                }
            }
        }
        enemyIdToPetId_[enemyId] = petId > 0 ? petId : 0;
        return enemyIdToPetId_[enemyId];
    }

    bool IsNightTime(rt::Runtime& r) noexcept {
        try {
            if (const auto* isNight = r.TryMethod("Azur.Gameplay.MapManager.MapManager", "IsNightTime",
                                                  "System.Boolean", {}, true)) {
                return r.Value<bool>(r.Invoke(isNight, nullptr));
            }
        } catch (...) {}
        return false;
    }

    void ScanWorldKibos(rt::Runtime& r, const SceneInfo& scene, std::vector<LiveMonsterRef>& liveRefs) {
        worldInstances_.clear();
        liveRefs.clear();

        for (auto& fam : families_) {
            fam.totalWorldCount = 0;
            fam.finalWorldCount = 0;
            fam.otherStagesWorldCount = 0;
            for (auto& st : fam.stages) st.worldCount = 0;
        }

        std::unordered_set<std::int32_t> seenLiveEntityIds;
        std::unordered_set<std::uint64_t> seenUnloadedPinKeys;

        auto recordInstance = [&](std::int32_t petId, std::int32_t worldMapId, std::int32_t entityId,
                                  std::int32_t slotIndex, const rt::Vec3& pos, bool isLive,
                                  rt::Object* entityHandle) {
            if (petId <= 0 || !rt::IsValidWorldPos(pos)) return;
            const auto famIt = petIdToFamilyIdx_.find(petId);
            const auto stIt = petIdToStageIdx_.find(petId);
            if (famIt == petIdToFamilyIdx_.end() || stIt == petIdToStageIdx_.end()) return;

            const auto fi = famIt->second;
            const auto si = stIt->second;
            auto& fam = families_[fi];
            fam.stages[si].worldCount += 1;
            fam.totalWorldCount += 1;
            if (si + 1u == fam.stages.size()) {
                fam.finalWorldCount += 1;
            } else {
                fam.otherStagesWorldCount += 1;
            }

            WorldKiboInstance inst{};
            inst.worldMapId = worldMapId;
            inst.entityId = entityId;
            inst.petId = petId;
            inst.familyId = fam.familyId;
            inst.familyIdx = fi;
            inst.stageIdx = si;
            inst.pos = pos;
            inst.isLive = isLive;

            if (isLive) {
                const std::uint32_t lo = entityId > 0 ? static_cast<std::uint32_t>(entityId)
                                                      : static_cast<std::uint32_t>(slotIndex + 1);
                inst.stableKey = (1ULL << 60) |
                                 (static_cast<std::uint64_t>(static_cast<std::uint32_t>(worldMapId)) << 32) |
                                 static_cast<std::uint64_t>(lo);
                inst.pinRepresentative = true;
            } else {
                const std::uint64_t groupPetKey =
                    (static_cast<std::uint64_t>(static_cast<std::uint32_t>(worldMapId)) << 32) |
                    static_cast<std::uint64_t>(static_cast<std::uint32_t>(petId));
                inst.stableKey = groupPetKey;
                inst.pinRepresentative = seenUnloadedPinKeys.insert(groupPetKey).second;
            }

            const std::size_t idx = worldInstances_.size();
            worldInstances_.push_back(inst);
            if (isLive && entityHandle != nullptr) {
                liveRefs.push_back({idx, entityHandle});
            }
        };

        // Source 1: Live wild Kibo monsters currently spawned in the world.
        try {
            const auto* getMonsters = r.TryMethod("Lens.Gameplay.Modules.BigWorld.EntityManager", "GetAllMonsters",
                                                  "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>",
                                                  {}, true);
            auto* monsterCls = r.TryClass(kMonsterEntity);
            if (getMonsters && monsterCls) {
                auto* list = r.Invoke(getMonsters, nullptr);
                if (list) {
                    auto* listCls = r.ClassOf(list);
                    const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(listCls, "get_Count", "System.Int32"), list));
                    const auto* getItem = r.Method(listCls, "get_Item", kEntityHandle, {"System.Int32"});
                    const auto* isValidMethod = r.Method(kEntityHandle, "IsValid", "System.Boolean");
                    const auto* getEntityMethod =
                        r.Method(kEntityHandle, "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity");
                    const auto* isDisappearingMethod = r.Method(monsterCls, "get_IsDisappearing", "System.Boolean");
                    auto* dataField = r.Field(monsterCls, "data", kMonsterData);
                    const auto* notCatchMethod = r.Method(kMonsterData, "NotCanBePetcatchType", "System.Boolean");
                    const auto* getCfgMethod = r.Method(kMonsterData, "get_config", "Azur.Gameplay.Table.TDEnemy");
                    const auto* getPosMethod =
                        r.Method("Lens.Gameplay.Modules.BigWorld.BaseData", "GetPosition", "UnityEngine.Vector3");
                    const auto* getBelongMethod = r.Method(kMonsterData, "get_BelongUnit", kEnemyUnit);
                    const auto* unitAliveMethod = r.Method(kEnemyUnit, "IsAlive", "System.Boolean");
                    const auto* unitObjIdMethod = r.Method(kEnemyUnit, "get_ObjID", "System.Int32");
                    const auto* unitEntityIdMethod = r.Method(kEnemyUnit, "get_EntityID", "System.Int32");
                    const auto* unitObjIndexMethod = r.Method(kEnemyUnit, "get_ObjIndex", "System.Int32");

                    const auto capped = (std::min)(count, 4096);
                    for (std::int32_t i = 0; i < capped; ++i) {
                        try {
                            auto* handle = r.Invoke(getItem, list, {&i});
                            if (!handle || !r.Value<bool>(r.Invoke(isValidMethod, handle))) continue;
                            auto* entity = r.Invoke(getEntityMethod, handle);
                            if (!entity || !r.Is(entity, monsterCls)) continue;
                            if (r.Value<bool>(r.Invoke(isDisappearingMethod, entity))) continue;
                            auto* data = r.Read<rt::Object*>(entity, dataField);
                            if (!data) continue;
                            if (r.Value<bool>(r.Invoke(notCatchMethod, data))) continue;

                            std::int32_t worldMapId = 0;
                            std::int32_t entityId = 0;
                            std::int32_t slotIndex = i;
                            if (auto* unit = r.Invoke(getBelongMethod, data)) {
                                if (!r.Value<bool>(r.Invoke(unitAliveMethod, unit))) continue;
                                worldMapId = r.Value<std::int32_t>(r.Invoke(unitObjIdMethod, unit));
                                entityId = r.Value<std::int32_t>(r.Invoke(unitEntityIdMethod, unit));
                                slotIndex = r.Value<std::int32_t>(r.Invoke(unitObjIndexMethod, unit));
                            }

                            auto* cfg = r.Invoke(getCfgMethod, data);
                            if (!cfg) continue;
                            const auto enemyId =
                                r.Value<std::int32_t>(r.Invoke(r.Method(r.ClassOf(cfg), "get_id", "System.Int32"), cfg));
                            const auto petId = ResolveEnemyPetId(r, enemyId);
                            if (petId <= 0) continue;

                            const auto pos = r.Value<rt::Vec3>(r.Invoke(getPosMethod, data), "UnityEngine.Vector3");
                            if (!rt::IsValidWorldPos(pos)) continue;

                            if (entityId > 0) seenLiveEntityIds.insert(entityId);
                            recordInstance(petId, worldMapId, entityId, slotIndex, pos, true, handle);
                        } catch (...) {}
                    }
                }
            }
        } catch (...) {}

        // Source 2: Map-wide enemy groups (loaded EnemyUnits not yet spawned + unloaded server groups).
        try {
            const auto loadedState = r.Enum(kEnemyState, "Loaded");
            const auto findingState = r.Enum(kEnemyState, "FindPoint");
            const auto loadingState = r.Enum(kEnemyState, "Loading");
            const auto fixedKind = r.Enum(kObjectKind, "FixedEnemies");
            const auto randomKind = r.Enum(kObjectKind, "RandomEnemies");
            const auto affixKind = r.Enum(kObjectKind, "AffixBoss");
            const auto chestKind = r.Enum(kObjectKind, "ChestEnemies");
            const bool isNight = IsNightTime(r);

            auto* groupUnitCls = r.TryClass("Azur.Gameplay.Units.World.WorldEnemyGroup");
            auto* groupSyncCls = r.TryClass(kGroupSync);
            auto* randomSyncCls = r.TryClass(kRandomSync);

            std::unordered_set<std::int32_t> processedWorldMapIds;
            const std::array<std::int32_t, 4> kinds{fixedKind, randomKind, affixKind, chestKind};

            for (const auto kind : kinds) {
                std::vector<std::int32_t> ids;
                for (const bool reborn : {false, true}) {
                    std::int32_t k = kind;
                    auto* listObj = r.Invoke(
                        r.Method(r.ClassOf(scene.mapService),
                                 reborn ? "GetObjectsIdByTypeFromRebornPos" : "GetObjectsIdByType",
                                 kIdsList, {kObjectKind}),
                        scene.mapService, {&k});
                    auto part = r.CopyIntList(listObj, 50000u);
                    if (!reborn && part.empty()) {
                        if (const auto* byWorld = r.TryMethod(r.ClassOf(scene.mapService), "GetObjectsIdByType",
                                                              kIdsList, {"System.Int32", kObjectKind})) {
                            auto w = scene.worldId;
                            part = r.CopyIntList(r.Invoke(byWorld, scene.mapService, {&w, &k}), 50000u);
                        }
                    }
                    ids.insert(ids.end(), part.begin(), part.end());
                }

                for (const auto worldMapId : ids) {
                    if (worldMapId <= 0 || !processedWorldMapIds.insert(worldMapId).second) continue;
                    try {
                        rt::Object* unit{};
                        if (scene.worldMapMgr) {
                            auto idArg = worldMapId;
                            unit = r.Invoke(r.Method(r.ClassOf(scene.worldMapMgr), "GetWorldMapUnit",
                                                     "Azur.Gameplay.Units.World.WorldUnit", {"System.Int32"}),
                                            scene.worldMapMgr, {&idArg});
                        }

                        // Case A: Loaded WorldEnemyGroup.
                        bool unitDisposed = false;
                        if (unit) {
                            if (const auto* isDisp = r.TryMethod(r.ClassOf(unit), "IsDispose", "System.Boolean")) {
                                unitDisposed = r.Value<bool>(r.Invoke(isDisp, unit));
                            }
                        }
                        if (unit && !unitDisposed && groupUnitCls && r.Is(unit, groupUnitCls) &&
                            r.Value<bool>(r.Invoke(r.Method(r.ClassOf(unit), "get_LogicActive", "System.Boolean"), unit))) {
                            auto* group = r.Invoke(r.Method(r.ClassOf(unit), "get_Group", kEnemyGroupUnit), unit);
                            if (group) {
                                auto* members = r.Invoke(
                                    r.Method(r.ClassOf(group), "GetEnemyUnitList",
                                             "System.Collections.Generic.List<Lens.Gameplay.Modules.Azur.EnemyUnit>"),
                                    group);
                                if (members) {
                                    const auto center = r.Value<rt::Vec3>(
                                        r.Invoke(r.Method(r.ClassOf(group), "get_GroupCenter", "UnityEngine.Vector3"), group),
                                        "UnityEngine.Vector3");
                                    const auto mCount = r.Value<std::int32_t>(
                                        r.Invoke(r.Method(r.ClassOf(members), "get_Count", "System.Int32"), members));
                                    const auto* getMember =
                                        r.Method(r.ClassOf(members), "get_Item", kEnemyUnit, {"System.Int32"});
                                    const auto cap = (std::min)(mCount, 256);
                                    for (std::int32_t mi = 0; mi < cap; ++mi) {
                                        auto* enemy = r.Invoke(getMember, members, {&mi});
                                        if (!enemy) continue;
                                        auto* eCls = r.ClassOf(enemy);
                                        const auto state = r.Value<std::int32_t>(
                                            r.Invoke(r.Method(eCls, "get_StateType", kEnemyState), enemy), kEnemyState);
                                        if (state != findingState && state != loadingState &&
                                            (state != loadedState ||
                                             !r.Value<bool>(r.Invoke(r.Method(eCls, "IsAlive", "System.Boolean"), enemy)))) {
                                            continue;
                                        }
                                        const auto eid = r.Value<std::int32_t>(
                                            r.Invoke(r.Method(eCls, "get_EntityID", "System.Int32"), enemy));
                                        if (eid > 0 && seenLiveEntityIds.contains(eid)) continue;

                                        const auto cfgId = r.Value<std::int32_t>(
                                            r.Invoke(r.Method(eCls, "GetConfigId", "System.Int32"), enemy));
                                        const auto petId = ResolveEnemyPetId(r, cfgId);
                                        if (petId <= 0) continue;

                                        const auto pos =
                                            (state == loadedState)
                                                ? r.Value<rt::Vec3>(
                                                      r.Invoke(r.Method(eCls, "GetPosition", "UnityEngine.Vector3"), enemy),
                                                      "UnityEngine.Vector3")
                                                : center;
                                        recordInstance(petId, worldMapId, eid, mi, pos, state == loadedState, nullptr);
                                    }
                                    continue;
                                }
                            }
                        }

                        // Case B: Unloaded active map group (FixedEnemies, RandomEnemies, AffixBoss).
                        if (kind != fixedKind && kind != randomKind && kind != affixKind) continue;
                        auto idArg = worldMapId;
                        auto* server = r.Invoke(
                            r.Method(r.ClassOf(scene.mapService), "GetServerData", kObjectServerData, {"System.Int32"}),
                            scene.mapService, {&idArg});
                        if (!server) continue;
                        if (!r.Read<bool>(server, "active", "System.Boolean") ||
                            r.Read<bool>(server, "complete", "System.Boolean")) {
                            continue;
                        }
                        auto* sync = r.Ref(server, "_syncData", "Azur.Gameplay.World.Service.Map.SyncData");
                        if (!sync) continue;

                        auto wId = scene.worldId;
                        auto* mapRow = r.Invoke(
                            r.Method("Azur.Gameplay.Table.TDWorldmapTable", "GetData", "Azur.Gameplay.Table.TDWorldmap",
                                     {"System.Int32", "System.Int32"}, true),
                            nullptr, {&idArg, &wId});
                        if (!mapRow || r.Value<std::int32_t>(r.Invoke(r.Method(r.ClassOf(mapRow), "get_id", "System.Int32"), mapRow)) != worldMapId) {
                            continue;
                        }

                        std::int32_t groupId = 0;
                        if (kind == randomKind) {
                            if (!randomSyncCls || !r.Is(sync, randomSyncCls)) continue;
                            auto* results = r.Invoke(
                                r.Method(r.ClassOf(sync), "get_RandomResults",
                                         "System.Collections.Generic.Dictionary<System.UInt32,System.Int32>"),
                                sync);
                            if (results) {
                                std::vector<std::int32_t> variants;
                                for (auto* val : r.Items(results, 32u)) {
                                    if (!val) continue;
                                    const auto v = r.Value<std::int32_t>(val);
                                    if (v > 0) variants.push_back(v);
                                }
                                if (variants.size() == 1u) {
                                    groupId = variants.front();
                                } else if (variants.size() >= 2u) {
                                    // Time-period keyed random results (day/night): pick active period when unambiguous.
                                    const bool allSame = std::all_of(variants.begin(), variants.end(),
                                                                     [&](std::int32_t v) { return v == variants.front(); });
                                    if (allSame) {
                                        groupId = variants.front();
                                    } else {
                                        groupId = isNight ? variants[1] : variants[0];
                                    }
                                }
                            }
                        } else {
                            if (!groupSyncCls || !r.Is(sync, groupSyncCls)) continue;
                            groupId = r.Value<std::int32_t>(
                                r.Invoke(r.Method(r.ClassOf(mapRow), "get_expandId", "System.Int32"), mapRow));
                        }
                        if (groupId <= 0) continue;

                        auto* groupRow = r.TableRow("Azur.Gameplay.Table.TDWorldEnemyGroupTable",
                                                    "Azur.Gameplay.Table.TDWorldEnemyGroup", groupId);
                        if (!groupRow ||
                            r.Value<std::int32_t>(r.Invoke(r.Method(r.ClassOf(groupRow), "get_id", "System.Int32"), groupRow)) != groupId) {
                            continue;
                        }
                        auto* enemyListObj = r.Invoke(r.Method(r.ClassOf(groupRow), "get_enemyList", kIdsList), groupRow);
                        auto* visibleSlotsObj = r.Invoke(r.Method(r.ClassOf(sync), "get_VisibleEnemies", kIdsList), sync);
                        if (!enemyListObj || !visibleSlotsObj) continue;

                        const auto enemies = r.CopyIntList(enemyListObj, 256u);
                        const auto slots = r.CopyIntList(visibleSlotsObj, 256u);
                        if (enemies.empty() || slots.empty()) continue;

                        rt::Vec3 pos{};
                        if (r.Read<bool>(server, "hasBornPositionSet", "System.Boolean")) {
                            pos = r.Read<rt::Vec3>(server, "bornPosition", "UnityEngine.Vector3");
                        }
                        if (!rt::IsValidWorldPos(pos)) {
                            pos = r.Value<rt::Vec3>(
                                r.Invoke(r.Method(r.ClassOf(mapRow), "get_Position", "UnityEngine.Vector3"), mapRow),
                                "UnityEngine.Vector3");
                        }
                        if (!rt::IsValidWorldPos(pos) && scene.worldMapMgr) {
                            rt::Vec3 created{};
                            if (r.Value<bool>(r.Invoke(
                                    r.Method(r.ClassOf(scene.worldMapMgr), "GetWorldMapCreatePos", "System.Boolean",
                                             {"System.Int32", "UnityEngine.Vector3&"}),
                                    scene.worldMapMgr, {&idArg, &created}))) {
                                pos = created;
                            }
                        }
                        if (!rt::IsValidWorldPos(pos)) continue;

                        for (const auto slot : slots) {
                            if (slot < 0 || static_cast<std::size_t>(slot) >= enemies.size()) continue;
                            const auto petId = ResolveEnemyPetId(r, enemies[static_cast<std::size_t>(slot)]);
                            if (petId <= 0) continue;
                            recordInstance(petId, worldMapId, 0, slot, pos, false, nullptr);
                        }
                    } catch (...) {}
                }
            }
        } catch (...) {}
    }

    rt::Object* FindMapStore(rt::Runtime& r) {
        if (const auto* getMapMgr = r.TryMethod(kWorld, "get_MapMgr", "Azur.Gameplay.MapManager.MapManager", {}, true)) {
            if (auto* mapMgr = r.Invoke(getMapMgr, nullptr)) {
                if (const auto* getStore = r.TryMethod(r.ClassOf(mapMgr), "GetMapStore", kMapStore)) {
                    if (auto* store = r.Invoke(getStore, mapMgr)) return store;
                }
                if (const auto* getStoreProp = r.TryMethod(r.ClassOf(mapMgr), "get_mapStore", kMapStore)) {
                    if (auto* store = r.Invoke(getStoreProp, mapMgr)) return store;
                }
            }
        }
        auto* storeMgrCls = r.TryClass("Lens.Gameplay.UI.StoreManager");
        if (!storeMgrCls) return nullptr;
        auto* instField = r.TryField(storeMgrCls, "p_instance", "Lens.Gameplay.UI.StoreManager", true);
        auto* mgr = instField ? r.Static<rt::Object*>(instField) : nullptr;
        if (!mgr) return nullptr;
        auto* dict = r.Ref(mgr, "m_typeDict",
                           "System.Collections.Generic.Dictionary<System.Type,Lens.Gameplay.UI.BaseStore>");
        if (!dict) return nullptr;
        auto* key = r.SystemType(kMapStore);
        auto* dictCls = r.ClassOf(dict);
        if (!r.Value<bool>(r.Invoke(r.Method(dictCls, "ContainsKey", "System.Boolean", {"System.Type"}), dict, {key}))) {
            return nullptr;
        }
        auto* store = r.Invoke(r.Method(dictCls, "get_Item", "Lens.Gameplay.UI.BaseStore", {"System.Type"}), dict, {key});
        return (store && r.Is(store, r.Class(kMapStore))) ? store : nullptr;
    }

    std::int32_t ResolveExploreNodeType(rt::Runtime& r) {
        if (resolvedExploreNodeType_.has_value()) return *resolvedExploreNodeType_;

        // Inspect MiniMapTraceNodeOverlayFeature.TraceNodeTargetExcludeTypes at runtime so we pick
        // a mapSievingType rendered natively across 3D ScreenGuide, MiniMap, and BigMap.
        rt::Object* excludeSet{};
        try {
            if (auto* miniCls = r.TryClass("Lens.Gameplay.UI.MiniMapTraceNodeOverlayFeature")) {
                if (auto* f = r.TryField(miniCls, "TraceNodeTargetExcludeTypes",
                                         "System.Collections.Generic.HashSet<System.Int32>", true)) {
                    excludeSet = r.Static<rt::Object*>(f);
                }
            }
        } catch (...) {}

        auto isExcluded = [&](std::int32_t value) -> bool {
            if (!excludeSet) return false;
            try {
                auto v = value;
                return r.Value<bool>(r.Invoke(
                    r.Method(r.ClassOf(excludeSet), "Contains", "System.Boolean", {"System.Int32"}),
                    excludeSet, {&v}));
            } catch (...) {
                return false;
            }
        };

        for (const auto* candidate : {"explore", "kiboHabitat", "kiboGroup", "challenge"}) {
            if (const auto val = r.TryEnum(kMapSieving, candidate)) {
                if (!isExcluded(*val)) {
                    resolvedExploreNodeType_ = *val;
                    return *val;
                }
            }
        }
        const auto fallback = r.Enum(kMapSieving, "explore");
        resolvedExploreNodeType_ = fallback;
        return fallback;
    }

    void DispatchExploreTraceRefresh(rt::Runtime& r) noexcept {
        try {
            auto* mapStoreEvtCls = r.TryClass("Lens.Gameplay.UI.MapStoreEvent");
            if (!mapStoreEvtCls) return;
            auto* adapterCls = r.Api().v1.il2cpp_class_get_parent(mapStoreEvtCls);
            if (!adapterCls) return;

            auto evtVal = r.Enum(kMapStoreEventEnum, "refreshExploreNodeTrace");
            rt::Object* emptyVars{};
            try {
                emptyVars = r.New("Azur.Gameplay.Core.VarList", true);
            } catch (...) {}

            if (const auto* dispatchStatic = r.TryMethod(
                    adapterCls, "DispatchStatic", "System.Void",
                    {kMapStoreEventEnum, "Azur.Gameplay.Core.VarList"}, true)) {
                r.Invoke(dispatchStatic, nullptr, {&evtVal, emptyVars});
                return;
            }
            if (const auto* getInst = r.TryMethod(adapterCls, "get_instance", "@ref", {}, true)) {
                if (auto* inst = r.Invoke(getInst, nullptr)) {
                    if (const auto* dispatch = r.TryMethod(
                            r.ClassOf(inst), "Dispatch", "System.Void",
                            {kMapStoreEventEnum, "Azur.Gameplay.Core.VarList"})) {
                        r.Invoke(dispatch, inst, {&evtVal, emptyVars});
                    }
                }
            }
        } catch (...) {}
    }

    std::int32_t AllocateSlotId(std::unordered_map<std::uint64_t, std::int32_t>& map,
                                std::int32_t base, std::int32_t& cursor,
                                const std::unordered_set<std::int32_t>& usedIds,
                                std::uint64_t stableKey) {
        if (auto it = map.find(stableKey); it != map.end()) return it->second;
        for (std::int32_t tries = 0; tries < kIdSpan; ++tries) {
            const std::int32_t id = base + ((cursor++) % kIdSpan);
            if (!usedIds.contains(id)) {
                map[stableKey] = id;
                return id;
            }
        }
        const std::int32_t fallback = base + (cursor++ % kIdSpan);
        map[stableKey] = fallback;
        return fallback;
    }

    void ReconcileNativeExploreTargets(rt::Runtime& r, std::int32_t worldId, const double playerPos[3],
                                       const Settings& settings, TimePoint now) {
        auto* store = FindMapStore(r);
        if (!store) return;
        auto* list = r.Ref(store, "exploreNodeTargetInfos", kNodeTargetList);
        if (!list) return;

        const auto nodeType = ResolveExploreNodeType(r);
        std::vector<DesiredMarker> desired;
        std::unordered_set<std::uint64_t> familyClaimedKeys;
        std::unordered_set<std::int32_t> usedIds;

        // 1. Collect desired native tracking targets for ALL growth stages across ALL selected Kibo families.
        activeFamilyMarkerCount_ = 0;
        if (!settings.selectedFamilyIds.empty()) {
            std::unordered_set<std::int32_t> selectedSet(settings.selectedFamilyIds.begin(),
                                                         settings.selectedFamilyIds.end());
            std::unordered_map<std::int32_t, std::vector<const WorldKiboInstance*>> byFamily;
            byFamily.reserve(selectedSet.size());
            for (const auto& inst : worldInstances_) {
                if (inst.pinRepresentative && selectedSet.contains(inst.familyId)) {
                    byFamily[inst.familyId].push_back(&inst);
                }
            }
            for (auto& entry : byFamily) {
                auto& vec = entry.second;
                std::sort(vec.begin(), vec.end(), [&](const WorldKiboInstance* a, const WorldKiboInstance* b) {
                    return rt::SqDistanceToPlayer(a->pos, playerPos) < rt::SqDistanceToPlayer(b->pos, playerPos);
                });
            }

            // Interleave closest instances across tracked families round-robin so every family receives fair coverage.
            const auto cap = static_cast<std::size_t>((std::max)(1, settings.maxNativeMarkers));
            std::vector<const WorldKiboInstance*> candidates;
            candidates.reserve(cap);
            std::vector<std::size_t> cursors(settings.selectedFamilyIds.size(), 0u);
            bool progressed = true;
            while (candidates.size() < cap && progressed) {
                progressed = false;
                for (std::size_t i = 0; i < settings.selectedFamilyIds.size() && candidates.size() < cap; ++i) {
                    auto it = byFamily.find(settings.selectedFamilyIds[i]);
                    if (it == byFamily.end() || cursors[i] >= it->second.size()) continue;
                    candidates.push_back(it->second[cursors[i]++]);
                    progressed = true;
                }
            }

            for (const auto* c : candidates) {
                if (auto it = keyToFamilyNodeId_.find(c->stableKey); it != keyToFamilyNodeId_.end()) {
                    usedIds.insert(it->second);
                }
            }
            for (const auto* c : candidates) {
                const auto& fam = families_[c->familyIdx];
                const auto& st = fam.stages[c->stageIdx];
                DesiredMarker dm{};
                dm.stableKey = c->stableKey;
                dm.nodeId = AllocateSlotId(keyToFamilyNodeId_, kFamilyIdBase, nextFamilySlot_, usedIds, c->stableKey);
                usedIds.insert(dm.nodeId);
                dm.paramTag = kFamilyParamTag;
                dm.worldMapId = c->worldMapId;
                dm.petId = c->petId;
                dm.pos = c->pos;
                dm.icon = st.mapIcon.empty() ? fam.finalMapIcon : st.mapIcon;
                dm.name = st.name;
                dm.desc = fam.displayName;
                dm.isLive = c->isLive;
                familyClaimedKeys.insert(c->stableKey);
                desired.push_back(std::move(dm));
                ++activeFamilyMarkerCount_;
            }
        }

        // Prune stale family key->id entries no longer desired.
        std::erase_if(keyToFamilyNodeId_, [&](const auto& kv) { return !familyClaimedKeys.contains(kv.first); });

        // 2. Collect desired temporary native scan markers for nearby Kibos.
        activeScanMarkerCount_ = 0;
        std::unordered_set<std::uint64_t> scanClaimedKeys;
        if (settings.scanMarkNearbyKibos != 0 && scanActive_ && now < scanExpireAt_) {
            for (const auto& t : scanTargets_) {
                if (familyClaimedKeys.contains(t.stableKey)) continue;
                if (auto it = keyToScanNodeId_.find(t.stableKey); it != keyToScanNodeId_.end()) {
                    usedIds.insert(it->second);
                }
            }
            for (const auto& t : scanTargets_) {
                if (familyClaimedKeys.contains(t.stableKey)) continue;
                if (t.familyIdx >= families_.size() || t.stageIdx >= families_[t.familyIdx].stages.size()) continue;
                const auto& fam = families_[t.familyIdx];
                const auto& st = fam.stages[t.stageIdx];
                DesiredMarker dm{};
                dm.stableKey = t.stableKey;
                dm.nodeId = AllocateSlotId(keyToScanNodeId_, kScanIdBase, nextScanSlot_, usedIds, t.stableKey);
                usedIds.insert(dm.nodeId);
                dm.paramTag = kScanParamTag;
                dm.worldMapId = t.worldMapId;
                dm.petId = t.petId;
                dm.pos = t.pos;
                dm.icon = st.mapIcon.empty() ? fam.finalMapIcon : st.mapIcon;
                dm.name = st.name;
                dm.desc = fam.displayName;
                dm.isLive = t.isLive;
                scanClaimedKeys.insert(t.stableKey);
                desired.push_back(std::move(dm));
                ++activeScanMarkerCount_;
            }
        }
        std::erase_if(keyToScanNodeId_, [&](const auto& kv) { return !scanClaimedKeys.contains(kv.first); });

        // 3. Diff desired markers against live MapStore.exploreNodeTargetInfos without disturbing foreign traces.
        std::unordered_map<std::int32_t, const DesiredMarker*> desiredById;
        desiredById.reserve(desired.size());
        for (const auto& dm : desired) {
            desiredById.emplace(dm.nodeId, &dm);
        }

        auto* listCls = r.ClassOf(list);
        const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(listCls, "get_Count", "System.Int32"), list));
        const auto* getItem = r.Method(listCls, "get_Item", kNodeTargetInfo, {"System.Int32"});
        const auto* removeAt = r.Method(listCls, "RemoveAt", "System.Void", {"System.Int32"});
        const auto* addMethod = r.Method(listCls, "Add", "System.Void", {kNodeTargetInfo});

        auto* infoCls = r.Class(kNodeTargetInfo);
        auto* fSceneId = r.Field(infoCls, "sceneId", "System.UInt32");
        auto* fNodeType = r.Field(infoCls, "nodeType", "System.Int32");
        auto* fId = r.Field(infoCls, "id", "System.Int32");
        auto* fIcon = r.Field(infoCls, "icon", "System.String");
        auto* fPos = r.Field(infoCls, "pos", "UnityEngine.Vector3");
        auto* fIconBg = r.Field(infoCls, "iconBg", "System.String");
        auto* fName = r.Field(infoCls, "name", "System.String");
        auto* fDesc = r.Field(infoCls, "desc", "System.String");
        auto* fDeltaHeight = r.Field(infoCls, "deltaHeight", "System.Single");
        auto* fWorldMapId = r.Field(infoCls, "worldMapId", "System.Int32");
        auto* fFilterMarkId = r.Field(infoCls, "filterMarkId", "System.Int32");
        auto* fParam = r.Field(infoCls, "param", "System.Int32");
        auto* fMaxDist = r.Field(infoCls, "battleExploreMaxDistance", "System.Single");
        auto* fExpire = r.Field(infoCls, "battleExploreExpireAtRealtime", "System.Single");
        auto* fDisableProx = r.Field(infoCls, "battleExploreDisableProximityDispose", "System.Boolean");
        auto* fSnapshot = r.Field(infoCls, "battleExploreSnapshot", "System.Boolean");
        auto* fSnapPosOnly = r.Field(infoCls, "useSnapshotPosOnly", "System.Boolean");
        auto* fLivePos = r.Field(infoCls, "specialPetLivePositionResolved", "System.Boolean");
        auto* fIsTracing = r.Field(infoCls, "isTracing", "System.Boolean");

        bool structureChanged = false;
        std::unordered_set<std::int32_t> presentIds;

        for (std::int32_t i = count - 1; i >= 0; --i) {
            auto* item = r.Invoke(getItem, list, {&i});
            if (!item) continue;
            const auto param = r.Read<std::int32_t>(item, fParam);
            if (param != kFamilyParamTag && param != kScanParamTag) continue;

            const auto itemId = r.Read<std::int32_t>(item, fId);
            const auto itemScene = r.Read<std::uint32_t>(item, fSceneId);
            const auto it = desiredById.find(itemId);
            if (it == desiredById.end() || itemScene != static_cast<std::uint32_t>(worldId) ||
                it->second->paramTag != param || !presentIds.insert(itemId).second) {
                r.Invoke(removeAt, list, {&i});
                structureChanged = true;
                continue;
            }

            // Update moving Kibo position in-place without triggering UI rebuild flicker.
            const auto curPos = r.Read<rt::Vec3>(item, fPos);
            if (rt::SqDistance(curPos, it->second->pos) > 0.0625) {
                r.Set<rt::Vec3>(item, fPos, it->second->pos);
            }
            r.Set<bool>(item, fLivePos, it->second->isLive);
            r.Set<bool>(item, fIsTracing, true);
        }

        for (const auto& dm : desired) {
            if (presentIds.contains(dm.nodeId)) continue;
            auto* item = r.New(infoCls, true);
            r.Set<std::uint32_t>(item, fSceneId, static_cast<std::uint32_t>(worldId));
            r.Set<std::int32_t>(item, fNodeType, nodeType);
            r.Set<std::int32_t>(item, fId, dm.nodeId);
            r.SetRef(item, fIcon, r.String(dm.icon));
            r.Set<rt::Vec3>(item, fPos, dm.pos);
            r.SetRef(item, fIconBg, r.String(""));
            r.SetRef(item, fName, r.String(dm.name));
            r.SetRef(item, fDesc, r.String(dm.desc));
            r.Set<float>(item, fDeltaHeight, 1.8f);
            r.Set<std::int32_t>(item, fWorldMapId, dm.worldMapId);
            r.Set<std::int32_t>(item, fFilterMarkId, 0);
            r.Set<std::int32_t>(item, fParam, dm.paramTag);
            r.Set<float>(item, fMaxDist, 0.0f);
            r.Set<float>(item, fExpire, 0.0f);
            r.Set<bool>(item, fDisableProx, true);
            r.Set<bool>(item, fSnapshot, true);
            r.Set<bool>(item, fSnapPosOnly, true);
            r.Set<bool>(item, fLivePos, dm.isLive);
            r.Set<bool>(item, fIsTracing, true);
            r.Invoke(addMethod, list, {item});
            structureChanged = true;
        }

        if (structureChanged) {
            DispatchExploreTraceRefresh(r);
        }
    }

    void ClearOwnedNativeMarkers(rt::Runtime& r) noexcept {
        try {
            auto* store = FindMapStore(r);
            if (!store) return;
            auto* list = r.Ref(store, "exploreNodeTargetInfos", kNodeTargetList);
            if (!list) return;
            auto* listCls = r.ClassOf(list);
            const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(listCls, "get_Count", "System.Int32"), list));
            const auto* getItem = r.Method(listCls, "get_Item", kNodeTargetInfo, {"System.Int32"});
            const auto* removeAt = r.Method(listCls, "RemoveAt", "System.Void", {"System.Int32"});
            auto* infoCls = r.Class(kNodeTargetInfo);
            auto* fParam = r.Field(infoCls, "param", "System.Int32");
            bool removed = false;
            for (std::int32_t i = count - 1; i >= 0; --i) {
                auto* item = r.Invoke(getItem, list, {&i});
                if (!item) continue;
                const auto param = r.Read<std::int32_t>(item, fParam);
                if (param == kFamilyParamTag || param == kScanParamTag) {
                    r.Invoke(removeAt, list, {&i});
                    removed = true;
                }
            }
            if (removed) {
                DispatchExploreTraceRefresh(r);
            }
        } catch (...) {}
        keyToFamilyNodeId_.clear();
        keyToScanNodeId_.clear();
        activeFamilyMarkerCount_ = 0;
        activeScanMarkerCount_ = 0;
    }

    rt::Object* GetScanManager(rt::Runtime& r) noexcept {
        try {
            if (const auto* getScanMgr = r.TryMethod(kWorld, "get_ScanMgr", kScanManager, {}, true)) {
                return r.Invoke(getScanMgr, nullptr);
            }
        } catch (...) {}
        return nullptr;
    }

    void PollScanState(rt::Runtime& r, const Settings& settings, TimePoint now,
                       bool& justTriggered, float& outRange, float& outMarkTime) noexcept {
        justTriggered = false;
        outRange = 80.0f;
        outMarkTime = 12.0f;

        auto* scanMgr = GetScanManager(r);
        if (!scanMgr) {
            wasScanPlaying_ = false;
            return;
        }
        try {
            auto* cls = r.ClassOf(scanMgr);
            const bool playing = r.Value<bool>(r.Invoke(r.Method(cls, "get_ScanEffectPlaying", "System.Boolean"), scanMgr));
            if (playing && !wasScanPlaying_) {
                if (settings.scanMarkNearbyKibos != 0) {
                    justTriggered = true;
                    if (const auto* getRange = r.TryMethod(cls, "GetEffectiveScanRange", "System.Single")) {
                        const float v = r.Value<float>(r.Invoke(getRange, scanMgr));
                        if (std::isfinite(v) && v >= 5.0f) {
                            outRange = std::clamp(v, 10.0f, 300.0f);
                        }
                    }
                    if (const auto* getTime = r.TryMethod(cls, "GetEffectiveMarkTime", "System.Single")) {
                        const float v = r.Value<float>(r.Invoke(getTime, scanMgr));
                        if (std::isfinite(v) && v >= 1.0f) {
                            outMarkTime = std::clamp(v, 3.0f, 60.0f);
                        }
                    }
                }
            }
            wasScanPlaying_ = playing;
        } catch (...) {
            wasScanPlaying_ = false;
        }

        if (scanActive_ && (settings.scanMarkNearbyKibos == 0 || now >= scanExpireAt_)) {
            ClearScanMarks(r);
        }
    }

    void TriggerNearbyScanMarks(rt::Runtime& r, const double playerPos[3], float scanRange, float markTime,
                                std::int32_t maxScanMarkers, const std::vector<LiveMonsterRef>& liveRefs,
                                TimePoint now) {
        HideAllScanHuds(r);
        scanTargets_.clear();

        const double maxSqDist = static_cast<double>(scanRange) * static_cast<double>(scanRange);
        std::vector<std::size_t> candidateIndices;
        for (std::size_t i = 0; i < worldInstances_.size(); ++i) {
            const auto& inst = worldInstances_[i];
            if (!inst.pinRepresentative) continue;
            if (rt::SqDistanceToPlayer(inst.pos, playerPos) <= maxSqDist) {
                candidateIndices.push_back(i);
            }
        }
        std::sort(candidateIndices.begin(), candidateIndices.end(), [&](std::size_t a, std::size_t b) {
            return rt::SqDistanceToPlayer(worldInstances_[a].pos, playerPos) <
                   rt::SqDistanceToPlayer(worldInstances_[b].pos, playerPos);
        });
        const auto cap = static_cast<std::size_t>((std::max)(1, maxScanMarkers));
        if (candidateIndices.size() > cap) candidateIndices.resize(cap);

        std::unordered_map<std::size_t, rt::Object*> handleByInstance;
        for (const auto& ref : liveRefs) {
            handleByInstance[ref.instanceIdx] = ref.entityHandle;
        }

        auto* scanMgr = GetScanManager(r);
        const rt::MethodInfo* showScanHud =
            scanMgr ? r.TryMethod(r.ClassOf(scanMgr), "ShowScanHud", "System.Void",
                                  {kEntityHandle, "System.String", "System.Int32"})
                    : nullptr;

        for (const auto idx : candidateIndices) {
            const auto& inst = worldInstances_[idx];
            scanTargets_.push_back(inst);

            // Also attach the game's native floating Scan HUD above nearby live Kibos.
            if (scanMgr && showScanHud) {
                if (auto it = handleByInstance.find(idx); it != handleByInstance.end() && it->second != nullptr) {
                    try {
                        const auto& fam = families_[inst.familyIdx];
                        const auto& st = fam.stages[inst.stageIdx];
                        const std::string& iconPath = st.mapIcon.empty() ? fam.finalMapIcon : st.mapIcon;
                        std::int32_t elemType = fam.elementIds.empty() ? 0 : fam.elementIds.front();
                        if (!iconPath.empty()) {
                            r.Invoke(showScanHud, scanMgr, {it->second, r.String(iconPath), &elemType});
                            auto gc = r.Api().v1.il2cpp_gchandle_new(it->second, false);
                            if (gc) {
                                activeScanHuds_.push_back({inst.entityId, gc});
                            }
                        }
                    } catch (...) {}
                }
            }
        }

        scanActive_ = !scanTargets_.empty();
        if (scanActive_) {
            scanExpireAt_ = now + std::chrono::milliseconds(static_cast<std::int64_t>(markTime * 1000.0f));
        }
    }

    void RefreshActiveScanTargets(rt::Runtime& r, const Settings& settings, TimePoint now) {
        if (!scanActive_ || settings.scanMarkNearbyKibos == 0 || now >= scanExpireAt_) {
            ClearScanMarks(r);
            return;
        }

        std::unordered_map<std::uint64_t, const WorldKiboInstance*> liveLookup;
        liveLookup.reserve(worldInstances_.size());
        for (const auto& inst : worldInstances_) {
            liveLookup[inst.stableKey] = &inst;
        }

        std::vector<WorldKiboInstance> updated;
        updated.reserve(scanTargets_.size());
        for (auto& old : scanTargets_) {
            if (auto it = liveLookup.find(old.stableKey); it != liveLookup.end()) {
                updated.push_back(*it->second);
            }
        }
        scanTargets_ = std::move(updated);
        if (scanTargets_.empty()) {
            ClearScanMarks(r);
        }
    }

    void ClearScanMarks(rt::Runtime& r) noexcept {
        HideAllScanHuds(r);
        scanTargets_.clear();
        scanActive_ = false;
        activeScanMarkerCount_ = 0;
    }

    void HideAllScanHuds(rt::Runtime& r) noexcept {
        if (activeScanHuds_.empty()) return;
        auto* scanMgr = GetScanManager(r);
        const rt::MethodInfo* hideScanHud =
            scanMgr ? r.TryMethod(r.ClassOf(scanMgr), "HideScanHud", "System.Void", {kWorldEntity}) : nullptr;
        const rt::MethodInfo* isValid = r.TryMethod(kEntityHandle, "IsValid", "System.Boolean");
        const rt::MethodInfo* getEntity =
            r.TryMethod(kEntityHandle, "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity");
        auto* worldEntCls = r.TryClass(kWorldEntity);

        const auto& api = r.Api().v1;
        for (auto& hud : activeScanHuds_) {
            if (!hud.entityHandleGc) continue;
            if (scanMgr && hideScanHud && isValid && getEntity && worldEntCls) {
                try {
                    if (auto* handle = api.il2cpp_gchandle_get_target(hud.entityHandleGc)) {
                        if (r.Value<bool>(r.Invoke(isValid, handle))) {
                            if (auto* ent = r.Invoke(getEntity, handle); ent && r.Is(ent, worldEntCls)) {
                                r.Invoke(hideScanHud, scanMgr, {ent});
                            }
                        }
                    }
                } catch (...) {}
            }
            api.il2cpp_gchandle_free(std::exchange(hud.entityHandleGc, nullptr));
        }
        activeScanHuds_.clear();
    }

    rt::Object* GetEnemyGroupManager(rt::Runtime& r) noexcept {
        try {
            if (const auto* getMgr = r.TryMethod(kWorld, "get_EnemyGroupMgr", kEnemyGroupManager, {}, true)) {
                return r.Invoke(getMgr, nullptr);
            }
        } catch (...) {}
        return nullptr;
    }

    rt::Object* GetStoryManager(rt::Runtime& r) noexcept {
        try {
            if (const auto* getMgr = r.TryMethod(kWorld, "get_StoryMgr", kStoryManager, {}, true)) {
                return r.Invoke(getMgr, nullptr);
            }
        } catch (...) {}
        return nullptr;
    }

    std::vector<rt::Object*> CollectLiveEnemyGroupUnits(rt::Runtime& r, rt::Object* groupMgr) {
        if (!groupMgr) return {};
        auto* mgrCls = r.ClassOf(groupMgr);
        if (const auto* getAll = r.TryMethod(mgrCls, "GetAllCreateEnemyGroupUnits", "@ref")) {
            if (auto* collection = r.Invoke(getAll, groupMgr)) {
                return r.Items(collection, 4096u);
            }
        }
        if (auto* fDict = r.TryField(mgrCls, "m_UUID2GroupDict", "@ref")) {
            if (auto* dict = r.Read<rt::Object*>(groupMgr, fDict)) {
                return r.Items(dict, 4096u);
            }
        }
        return {};
    }

    void RestoreSuppressedBossGroups(rt::Runtime& r) noexcept {
        if (suppressedBossGroupUuids_.empty()) return;
        try {
            auto* groupMgr = GetEnemyGroupManager(r);
            if (groupMgr) {
                auto* mgrCls = r.ClassOf(groupMgr);
                const auto worldState = r.TryEnum(kWorldEnemyState, "World");
                const auto units = CollectLiveEnemyGroupUnits(r, groupMgr);
                if (!units.empty()) {
                    auto* unitCls = r.TryClass(kEnemyGroupUnit);
                    const auto* getUuid = r.TryMethod(unitCls, "get_UUID", "System.UInt64");
                    const auto* setHasPlay =
                        r.TryMethod(unitCls, "set_HasPlayBattleStory", "System.Void", {"System.Boolean"});
                    const auto* getIsPlaying = r.TryMethod(unitCls, "get_IsPlayingBattleStory", "System.Boolean");
                    const auto* getState = r.TryMethod(unitCls, "get_CurrentEnemyState", kWorldEnemyState);
                    if (unitCls && getUuid && setHasPlay) {
                        for (auto* unit : units) {
                            if (!unit || !r.Is(unit, unitCls)) continue;
                            try {
                                const auto uuid = r.Value<std::uint64_t>(r.Invoke(getUuid, unit));
                                if (!suppressedBossGroupUuids_.contains(uuid)) continue;
                                if (getIsPlaying && r.Value<bool>(r.Invoke(getIsPlaying, unit))) continue;
                                if (getState && worldState.has_value()) {
                                    const auto st =
                                        r.Value<std::int32_t>(r.Invoke(getState, unit), kWorldEnemyState);
                                    if (st != *worldState) continue;
                                }
                                bool val = false;
                                r.Invoke(setHasPlay, unit, {&val});
                            } catch (...) {}
                        }
                    }
                }
                // Remove only the UUIDs we proactively added from m_GroupBattleStoryHadPlayRecord.
                if (auto* fRecord = r.TryField(mgrCls, "m_GroupBattleStoryHadPlayRecord", "@ref")) {
                    if (auto* dict = r.Read<rt::Object*>(groupMgr, fRecord)) {
                        for (auto* hashSet : r.Items(dict, 64u)) {
                            if (!hashSet) continue;
                            const auto* removeMethod =
                                r.TryMethod(r.ClassOf(hashSet), "Remove", "System.Boolean", {"System.UInt64"});
                            if (!removeMethod) continue;
                            for (std::uint64_t uuid : suppressedBossGroupUuids_) {
                                try {
                                    r.Invoke(removeMethod, hashSet, {&uuid});
                                } catch (...) {}
                            }
                        }
                    }
                }
            }
        } catch (...) {}
        suppressedBossGroupUuids_.clear();
    }

    void TickFieldBossCutsceneSkip(rt::Runtime& r, const Settings& settings, TimePoint now) noexcept {
        if (settings.autoSkipFieldBossCutscene == 0) {
            if (!suppressedBossGroupUuids_.empty()) {
                RestoreSuppressedBossGroups(r);
            }
            return;
        }

        try {
            auto* storyMgr = GetStoryManager(r);
            auto* storyCls = storyMgr ? r.ClassOf(storyMgr) : nullptr;
            const auto* getStoryPlaying =
                storyCls ? r.TryMethod(storyCls, "get_IsPlaying", "System.Boolean") : nullptr;
            const bool storyPlaying =
                storyMgr && getStoryPlaying && r.Value<bool>(r.Invoke(getStoryPlaying, storyMgr));

            const bool needGroupScan = storyPlaying || (now - lastBossGroupScan_) >= std::chrono::milliseconds(120);
            bool anyFieldBossPlayingStory = false;
            bool anyTaskGroupPlayingStory = false;
            std::unordered_set<std::int32_t> activeFieldBossStoryIds;

            if (needGroupScan) {
                lastBossGroupScan_ = now;
                if (auto* groupMgr = GetEnemyGroupManager(r)) {
                    auto* mgrCls = r.ClassOf(groupMgr);
                    const auto units = CollectLiveEnemyGroupUnits(r, groupMgr);
                    auto* unitCls = r.TryClass(kEnemyGroupUnit);
                    const auto* getUuid = r.TryMethod(unitCls, "get_UUID", "System.UInt64");
                    const auto* getGroupId = r.TryMethod(unitCls, "get_GroupID", "System.Int32");
                    const auto* getObjType = r.TryMethod(unitCls, "get_ObjType", kFightObjType);
                    const auto* getHasPlay = r.TryMethod(unitCls, "get_HasPlayBattleStory", "System.Boolean");
                    const auto* setHasPlay =
                        r.TryMethod(unitCls, "set_HasPlayBattleStory", "System.Void", {"System.Boolean"});
                    const auto* getIsPlaying = r.TryMethod(unitCls, "get_IsPlayingBattleStory", "System.Boolean");
                    const auto* cancelReplay = r.TryMethod(unitCls, "CancelReplayBattleStoryTimer", "System.Void");
                    const auto* getState = r.TryMethod(unitCls, "get_CurrentEnemyState", kWorldEnemyState);
                    const auto* getConfig = r.TryMethod(unitCls, "get_Config", kWorldEnemyGroupRow);
                    auto* fBelongTask = r.TryField(unitCls, "belongTaskId", "System.Int32");
                    const auto* getBattleStartTl = r.TryMethod(
                        mgrCls, "GetBattleStartTimeLine", "System.Boolean", {kEnemyGroupUnit, "System.Int32&"});
                    const auto* setStoryRecord =
                        r.TryMethod(mgrCls, "SetEnemyGroupBattleStoryRecord", "System.Void", {"System.UInt64"});

                    const auto taskMonsterType = r.TryEnum(kFightObjType, "FOTaskMonster");
                    const auto enteringBattleState = r.TryEnum(kWorldEnemyState, "EnteringBattle");

                    if (unitCls && getUuid && getGroupId) {
                        for (auto* unit : units) {
                            if (!unit || !r.Is(unit, unitCls)) continue;
                            try {
                                const std::int32_t belongTaskId =
                                    fBelongTask ? r.Read<std::int32_t>(unit, fBelongTask) : 0;
                                std::int32_t objType = 0;
                                if (getObjType) {
                                    objType = r.Value<std::int32_t>(r.Invoke(getObjType, unit), kFightObjType);
                                }
                                const bool isPlayingBattleStory =
                                    getIsPlaying && r.Value<bool>(r.Invoke(getIsPlaying, unit));
                                const bool isTaskGroup =
                                    (belongTaskId != 0) || (taskMonsterType.has_value() && objType == *taskMonsterType);
                                if (isTaskGroup) {
                                    if (isPlayingBattleStory) anyTaskGroupPlayingStory = true;
                                    continue;
                                }

                                const auto uuid = r.Value<std::uint64_t>(r.Invoke(getUuid, unit));
                                const auto groupId = r.Value<std::int32_t>(r.Invoke(getGroupId, unit));

                                std::int32_t timelineId = 0;
                                if (auto it = enemyGroupTimelineById_.find(groupId);
                                    it != enemyGroupTimelineById_.end()) {
                                    timelineId = it->second.battleStartTimeline;
                                } else if (getConfig) {
                                    if (auto* cfg = r.Invoke(getConfig, unit)) {
                                        auto* cfgCls = r.ClassOf(cfg);
                                        const auto* getCfgId = r.TryMethod(cfgCls, "get_id", "System.Int32");
                                        const auto* getCfgTl =
                                            r.TryMethod(cfgCls, "get_battleStartTimeline", "System.Int32");
                                        if (getCfgId && getCfgTl &&
                                            r.Value<std::int32_t>(r.Invoke(getCfgId, cfg)) > 0) {
                                            timelineId = r.Value<std::int32_t>(r.Invoke(getCfgTl, cfg));
                                        }
                                    }
                                }
                                if (getBattleStartTl) {
                                    std::int32_t dynTl = 0;
                                    if (r.Value<bool>(r.Invoke(getBattleStartTl, groupMgr, {unit, &dynTl})) &&
                                        dynTl > 0) {
                                        timelineId = dynTl;
                                    }
                                }

                                if (timelineId > 0) {
                                    activeFieldBossStoryIds.insert(timelineId);
                                }
                                if (isPlayingBattleStory) {
                                    anyFieldBossPlayingStory = true;
                                }

                                // Layer 1: proactively mark non-task field boss groups as having played their intro
                                // before EnteringBattle builds its StoryProcess, avoiding screen flash/camera hijack.
                                if (timelineId > 0 && !isPlayingBattleStory && getHasPlay && setHasPlay) {
                                    const bool hasPlayed = r.Value<bool>(r.Invoke(getHasPlay, unit));
                                    if (!hasPlayed) {
                                        bool isEntering = false;
                                        if (getState && enteringBattleState.has_value()) {
                                            const auto st =
                                                r.Value<std::int32_t>(r.Invoke(getState, unit), kWorldEnemyState);
                                            isEntering = (st == *enteringBattleState);
                                        }
                                        if (!isEntering) {
                                            bool yes = true;
                                            r.Invoke(setHasPlay, unit, {&yes});
                                            if (cancelReplay) {
                                                r.Invoke(cancelReplay, unit);
                                            }
                                            if (setStoryRecord && uuid != 0u) {
                                                std::uint64_t idArg = uuid;
                                                r.Invoke(setStoryRecord, groupMgr, {&idArg});
                                            }
                                            if (uuid != 0u) {
                                                suppressedBossGroupUuids_.insert(uuid);
                                            }
                                        }
                                    }
                                }
                            } catch (...) {}
                        }
                    }
                }
            }

            // Layer 2: if a field boss cutscene still started, cleanly skip it once PlaySectionStart is reached.
            if (!storyPlaying || !storyMgr || !storyCls || anyTaskGroupPlayingStory) return;

            if (const auto* isNpcDialog = r.TryMethod(storyCls, "get_IsNpcDialog", "System.Boolean")) {
                if (r.Value<bool>(r.Invoke(isNpcDialog, storyMgr))) return;
            }
            if (const auto* getStoryType = r.TryMethod(storyCls, "get_storyType", kStoryType)) {
                const auto stType = r.Value<std::int32_t>(r.Invoke(getStoryType, storyMgr), kStoryType);
                const auto npcType = r.TryEnum(kStoryType, "NpcDialog");
                const auto freedomType = r.TryEnum(kStoryType, "FreedomDialog");
                if ((npcType.has_value() && stType == *npcType) ||
                    (freedomType.has_value() && stType == *freedomType)) {
                    return;
                }
            }

            std::int32_t storyId = 0;
            if (const auto* getStoryId = r.TryMethod(storyCls, "get_storyId", "System.Int32")) {
                storyId = r.Value<std::int32_t>(r.Invoke(getStoryId, storyMgr));
            }
            const bool isFieldBossStory =
                anyFieldBossPlayingStory ||
                (storyId > 0 &&
                 (activeFieldBossStoryIds.contains(storyId) || bossBattleStartStoryIds_.contains(storyId)));
            if (!isFieldBossStory) return;

            const auto playSectionStart = r.TryEnum(kStoryState, "PlaySectionStart");
            const auto* getCurState = r.TryMethod(storyCls, "get_CurrentState", kStoryState);
            if (!playSectionStart.has_value() || !getCurState) return;
            const auto curState = r.Value<std::int32_t>(r.Invoke(getCurState, storyMgr), kStoryState);
            if (curState != *playSectionStart) return;

            if (storyId == lastSkippedStoryId_ &&
                (now - lastStorySkipAttempt_) < std::chrono::milliseconds(350)) {
                return;
            }
            lastSkippedStoryId_ = storyId;
            lastStorySkipAttempt_ = now;

            const auto* getForceSkip =
                r.TryMethod(storyCls, "get_IsDebugForceCanSkip", "System.Boolean", {}, true);
            const auto* setForceSkip =
                r.TryMethod(storyCls, "set_IsDebugForceCanSkip", "System.Void", {"System.Boolean"}, true);
            bool prevForce = false;
            bool toggledForce = false;
            if (getForceSkip && setForceSkip) {
                prevForce = r.Value<bool>(r.Invoke(getForceSkip, nullptr));
                if (!prevForce) {
                    bool enable = true;
                    r.Invoke(setForceSkip, nullptr, {&enable});
                    toggledForce = true;
                }
            }
            struct ForceSkipGuard {
                rt::Runtime& runtime;
                const rt::MethodInfo* setter;
                bool previous;
                bool active;
                ~ForceSkipGuard() {
                    if (active && setter) {
                        try {
                            bool val = previous;
                            runtime.Invoke(setter, nullptr, {&val});
                        } catch (...) {}
                    }
                }
            } guard{r, setForceSkip, prevForce, toggledForce};

            bool skipped = false;
            if (const auto* skipStory = r.TryMethod(storyCls, "SkipStory", "System.Boolean")) {
                skipped = r.Value<bool>(r.Invoke(skipStory, storyMgr));
            }
            if (!skipped) {
                if (const auto* getPageStory = r.TryMethod(storyCls, "GetPageStory", kPageStory, {}, true)) {
                    if (auto* page = r.Invoke(getPageStory, nullptr)) {
                        if (const auto* skipCurrent =
                                r.TryMethod(r.ClassOf(page), "SkipCurrentStory", "System.Void")) {
                            r.Invoke(skipCurrent, page);
                            skipped = true;
                        }
                    }
                }
            }
            if (!skipped) {
                if (const auto* stopStory = r.TryMethod(storyCls, "Stop", "System.Boolean")) {
                    static_cast<void>(r.Invoke(stopStory, storyMgr));
                }
            }
        } catch (...) {}
    }

    void PublishStatusOnly(bool worldReady, std::int32_t worldId, const Settings& settings, TimePoint now) noexcept {
        std::scoped_lock lock(snapshotMutex_);
        uiSnapshot_.worldReady = worldReady;
        uiSnapshot_.catalogReady = catalogBuilt_;
        uiSnapshot_.currentWorldId = worldId;
        uiSnapshot_.trackedFamilyIds = settings.selectedFamilyIds;
        uiSnapshot_.activeFamilyNativeMarkers = activeFamilyMarkerCount_;
        uiSnapshot_.scanMarkActive = scanActive_ && now < scanExpireAt_;
        uiSnapshot_.activeScanMarkers = activeScanMarkerCount_;
        uiSnapshot_.scanRemainingSeconds =
            uiSnapshot_.scanMarkActive
                ? (std::max)(0.0f, std::chrono::duration<float>(scanExpireAt_ - now).count())
                : 0.0f;
    }

    void PublishScanCountdown(TimePoint now) noexcept {
        std::scoped_lock lock(snapshotMutex_);
        uiSnapshot_.scanMarkActive = scanActive_ && now < scanExpireAt_;
        uiSnapshot_.scanRemainingSeconds =
            uiSnapshot_.scanMarkActive
                ? (std::max)(0.0f, std::chrono::duration<float>(scanExpireAt_ - now).count())
                : 0.0f;
    }

    void PublishFullSnapshot(bool worldReady, std::int32_t worldId, const Settings& settings, TimePoint now) {
        std::vector<std::string> trackedNames;
        trackedNames.reserve(settings.selectedFamilyIds.size());
        std::int32_t trackedStages = 0;
        std::int32_t trackedTotal = 0;
        for (const auto fid : settings.selectedFamilyIds) {
            if (auto it = familyIdToIdx_.find(fid); it != familyIdToIdx_.end()) {
                const auto& fam = families_[it->second];
                trackedNames.push_back(fam.displayName);
                trackedStages += static_cast<std::int32_t>(fam.stages.size());
                trackedTotal += fam.totalWorldCount;
            } else {
                trackedNames.push_back(std::to_string(fid));
            }
        }

        std::scoped_lock lock(snapshotMutex_);
        uiSnapshot_.worldReady = worldReady;
        uiSnapshot_.catalogReady = catalogBuilt_;
        uiSnapshot_.currentWorldId = worldId;
        uiSnapshot_.trackedFamilyIds = settings.selectedFamilyIds;
        uiSnapshot_.trackedFamilyNames = std::move(trackedNames);
        uiSnapshot_.trackedStageCount = trackedStages;
        uiSnapshot_.trackedWorldTotal = trackedTotal;
        uiSnapshot_.activeFamilyNativeMarkers = activeFamilyMarkerCount_;
        uiSnapshot_.scanMarkActive = scanActive_ && now < scanExpireAt_;
        uiSnapshot_.activeScanMarkers = activeScanMarkerCount_;
        uiSnapshot_.scanRemainingSeconds =
            uiSnapshot_.scanMarkActive
                ? (std::max)(0.0f, std::chrono::duration<float>(scanExpireAt_ - now).count())
                : 0.0f;
        uiSnapshot_.elements = elements_;
        uiSnapshot_.families = families_;
        ++uiSnapshot_.revision;
    }

    rt::Cache cache_;
    PixelIconCache iconCache_;

    bool catalogBuilt_{};
    TimePoint nextCatalogAttempt_{};
    std::vector<ElementEntry> elements_;
    std::vector<KiboFamilyEntry> families_;
    std::unordered_map<std::int32_t, std::size_t> familyIdToIdx_;
    std::unordered_map<std::int32_t, std::size_t> petIdToFamilyIdx_;
    std::unordered_map<std::int32_t, std::size_t> petIdToStageIdx_;
    std::unordered_map<std::int32_t, std::int32_t> enemyIdToPetId_;
    std::unordered_map<std::int32_t, EnemyGroupTimelineInfo> enemyGroupTimelineById_;
    std::unordered_set<std::int32_t> bossBattleStartStoryIds_;

    std::int32_t currentWorldId_{};
    bool hasSyncedSelection_{};
    std::vector<std::int32_t> lastSelectedFamilyIds_;
    std::int32_t lastMaxMarkers_{-1};
    std::int32_t lastScanMaxMarkers_{-1};
    TimePoint lastWorldScan_{};
    std::optional<std::int32_t> resolvedExploreNodeType_;

    TimePoint lastBossGroupScan_{};
    TimePoint lastStorySkipAttempt_{};
    std::int32_t lastSkippedStoryId_{};
    std::unordered_set<std::uint64_t> suppressedBossGroupUuids_;

    std::vector<WorldKiboInstance> worldInstances_;
    std::unordered_map<std::uint64_t, std::int32_t> keyToFamilyNodeId_;
    std::unordered_map<std::uint64_t, std::int32_t> keyToScanNodeId_;
    std::int32_t nextFamilySlot_{};
    std::int32_t nextScanSlot_{};
    std::int32_t activeFamilyMarkerCount_{};

    bool wasScanPlaying_{};
    bool scanActive_{};
    TimePoint scanExpireAt_{};
    std::vector<WorldKiboInstance> scanTargets_;
    std::vector<ActiveScanHud> activeScanHuds_;
    std::int32_t activeScanMarkerCount_{};

    mutable std::mutex snapshotMutex_;
    UiSnapshot uiSnapshot_;
};

} // namespace kibo_tracing
