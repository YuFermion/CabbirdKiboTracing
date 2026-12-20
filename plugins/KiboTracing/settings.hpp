#pragma once

#include <cabbird/sdk/config_save_queue.hpp>
#include <cabbird/sdk/cpp.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace kibo_tracing {

inline constexpr char kConfigSchemaId[] = "kibo-tracing-settings";
inline constexpr std::uint32_t kConfigSchemaVersion = 2u;
inline constexpr std::size_t kMaxTrackedFamilies = 64u;
inline constexpr std::int32_t kMinMaxMarkers = 1;
inline constexpr std::int32_t kMaxMaxMarkers = 128;
inline constexpr std::int32_t kDefaultMaxMarkers = 64;
inline constexpr std::int32_t kMinScanMarkers = 1;
inline constexpr std::int32_t kMaxScanMarkers = 32;
inline constexpr std::int32_t kDefaultScanMarkers = 24;

struct Settings {
    std::vector<std::int32_t> selectedFamilyIds;
    int scanMarkNearbyKibos{1};
    int autoSkipFieldBossCutscene{0};
    int onlyCurrentMap{0};
    int showPixelIcons{1};
    std::int32_t maxNativeMarkers{kDefaultMaxMarkers};
    std::int32_t scanMaxMarkers{kDefaultScanMarkers};

    bool operator==(const Settings&) const = default;
};

inline bool IsFamilySelected(const Settings& s, std::int32_t familyId) noexcept {
    if (familyId <= 0) return false;
    return std::find(s.selectedFamilyIds.begin(), s.selectedFamilyIds.end(), familyId) != s.selectedFamilyIds.end();
}

inline void ToggleFamilySelected(Settings& s, std::int32_t familyId) {
    if (familyId <= 0) return;
    const auto it = std::find(s.selectedFamilyIds.begin(), s.selectedFamilyIds.end(), familyId);
    if (it != s.selectedFamilyIds.end()) {
        s.selectedFamilyIds.erase(it);
    } else if (s.selectedFamilyIds.size() < kMaxTrackedFamilies) {
        s.selectedFamilyIds.push_back(familyId);
    }
}

inline void ClearSelectedFamilies(Settings& s) noexcept {
    s.selectedFamilyIds.clear();
}

inline void Sanitize(Settings& s) noexcept {
    s.selectedFamilyIds.erase(
        std::remove_if(s.selectedFamilyIds.begin(), s.selectedFamilyIds.end(),
                       [](std::int32_t id) { return id <= 0; }),
        s.selectedFamilyIds.end());
    std::sort(s.selectedFamilyIds.begin(), s.selectedFamilyIds.end());
    s.selectedFamilyIds.erase(std::unique(s.selectedFamilyIds.begin(), s.selectedFamilyIds.end()),
                              s.selectedFamilyIds.end());
    if (s.selectedFamilyIds.size() > kMaxTrackedFamilies) {
        s.selectedFamilyIds.resize(kMaxTrackedFamilies);
    }
    s.scanMarkNearbyKibos = s.scanMarkNearbyKibos ? 1 : 0;
    s.autoSkipFieldBossCutscene = s.autoSkipFieldBossCutscene ? 1 : 0;
    s.onlyCurrentMap = s.onlyCurrentMap ? 1 : 0;
    s.showPixelIcons = s.showPixelIcons ? 1 : 0;
    s.maxNativeMarkers = std::clamp(s.maxNativeMarkers, kMinMaxMarkers, kMaxMaxMarkers);
    s.scanMaxMarkers = std::clamp(s.scanMaxMarkers, kMinScanMarkers, kMaxScanMarkers);
}

inline std::string_view ConfigSchemaJson() noexcept {
    return R"({
  "type": "object",
  "additionalProperties": false,
  "properties": {
    "selectedFamilyIds": {
      "type": "array",
      "items": { "type": "integer", "minimum": 1, "maximum": 2147483647 },
      "maxItems": 64
    },
    "scanMarkNearbyKibos": { "type": "integer", "minimum": 0, "maximum": 1 },
    "autoSkipFieldBossCutscene": { "type": "integer", "minimum": 0, "maximum": 1 },
    "onlyCurrentMap": { "type": "integer", "minimum": 0, "maximum": 1 },
    "showPixelIcons": { "type": "integer", "minimum": 0, "maximum": 1 },
    "maxNativeMarkers": { "type": "integer", "minimum": 1, "maximum": 128 },
    "scanMaxMarkers": { "type": "integer", "minimum": 1, "maximum": 32 }
  },
  "required": [
    "selectedFamilyIds",
    "scanMarkNearbyKibos",
    "autoSkipFieldBossCutscene",
    "onlyCurrentMap",
    "showPixelIcons",
    "maxNativeMarkers",
    "scanMaxMarkers"
  ]
})";
}

inline std::string SerializeSettings(const Settings& raw) {
    Settings s = raw;
    Sanitize(s);
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out << "{"
        << "\"selectedFamilyIds\":[";
    for (std::size_t i = 0; i < s.selectedFamilyIds.size(); ++i) {
        if (i > 0u) out << ",";
        out << s.selectedFamilyIds[i];
    }
    out << "],"
        << "\"scanMarkNearbyKibos\":" << s.scanMarkNearbyKibos << ","
        << "\"autoSkipFieldBossCutscene\":" << s.autoSkipFieldBossCutscene << ","
        << "\"onlyCurrentMap\":" << s.onlyCurrentMap << ","
        << "\"showPixelIcons\":" << s.showPixelIcons << ","
        << "\"maxNativeMarkers\":" << s.maxNativeMarkers << ","
        << "\"scanMaxMarkers\":" << s.scanMaxMarkers
        << "}";
    return out.str();
}

class JsonHandle final {
public:
    JsonHandle(const CabbirdJsonServiceV1* json, CabbirdGenerationHandleV1 handle = {}) noexcept
        : json_(json), handle_(handle) {}
    JsonHandle(const JsonHandle&) = delete;
    JsonHandle& operator=(const JsonHandle&) = delete;
    ~JsonHandle() {
        if (json_ && json_->release && handle_.id != 0u) {
            static_cast<void>(json_->release(json_->user, handle_));
        }
    }
    [[nodiscard]] CabbirdGenerationHandleV1 Get() const noexcept { return handle_; }

private:
    const CabbirdJsonServiceV1* json_{};
    CabbirdGenerationHandleV1 handle_{};
};

inline bool ParseSettings(const CabbirdJsonServiceV1* json, std::string_view document, Settings& out) noexcept {
    try {
    if (!json || json->struct_size < sizeof(CabbirdJsonServiceV1) || !json->parse || !json->release ||
        !json->kind || !json->object_find || !json->number_value) {
        return false;
    }
    CabbirdGenerationHandleV1 root_raw{};
    if (!cabbird::sdk::Succeeded(json->parse(json->user, cabbird::sdk::StringView(document), &root_raw))) {
        return false;
    }
    JsonHandle root(json, root_raw);
    std::uint32_t root_kind{};
    if (!cabbird::sdk::Succeeded(json->kind(json->user, root.Get(), &root_kind)) ||
        root_kind != CABBIRD_JSON_V1_OBJECT) {
        return false;
    }

    Settings loaded = out;
    const auto read_number = [&](std::string_view key, double& dest) -> bool {
        CabbirdGenerationHandleV1 child_raw{};
        if (!cabbird::sdk::Succeeded(
                json->object_find(json->user, root.Get(), cabbird::sdk::StringView(key), &child_raw))) {
            return false;
        }
        JsonHandle child(json, child_raw);
        std::uint32_t child_kind{};
        if (!cabbird::sdk::Succeeded(json->kind(json->user, child.Get(), &child_kind)) ||
            child_kind != CABBIRD_JSON_V1_NUMBER) {
            return false;
        }
        double value{};
        if (!cabbird::sdk::Succeeded(json->number_value(json->user, child.Get(), &value)) ||
            !std::isfinite(value)) {
            return false;
        }
        dest = value;
        return true;
    };

    const auto read_toggle = [&](std::string_view key, int& dest) {
        double v{};
        if (read_number(key, v)) dest = (v >= 0.5) ? 1 : 0;
    };

    bool readFamilyArray = false;
    if (json->array_size && json->array_item) {
        CabbirdGenerationHandleV1 arr_raw{};
        if (cabbird::sdk::Succeeded(
                json->object_find(json->user, root.Get(), cabbird::sdk::StringView("selectedFamilyIds"), &arr_raw))) {
            JsonHandle arr(json, arr_raw);
            std::uint32_t arr_kind{};
            if (cabbird::sdk::Succeeded(json->kind(json->user, arr.Get(), &arr_kind)) &&
                arr_kind == CABBIRD_JSON_V1_ARRAY) {
                std::size_t count{};
                if (cabbird::sdk::Succeeded(json->array_size(json->user, arr.Get(), &count))) {
                    loaded.selectedFamilyIds.clear();
                    const std::size_t limit = (std::min)(count, kMaxTrackedFamilies);
                    for (std::size_t i = 0; i < limit; ++i) {
                        CabbirdGenerationHandleV1 item_raw{};
                        if (!cabbird::sdk::Succeeded(json->array_item(json->user, arr.Get(), i, &item_raw))) {
                            continue;
                        }
                        JsonHandle item(json, item_raw);
                        std::uint32_t item_kind{};
                        double val{};
                        if (cabbird::sdk::Succeeded(json->kind(json->user, item.Get(), &item_kind)) &&
                            item_kind == CABBIRD_JSON_V1_NUMBER &&
                            cabbird::sdk::Succeeded(json->number_value(json->user, item.Get(), &val)) &&
                            std::isfinite(val) && val >= 1.0 && val <= 2147483647.0) {
                            loaded.selectedFamilyIds.push_back(static_cast<std::int32_t>(std::llround(val)));
                        }
                    }
                    readFamilyArray = true;
                }
            }
        }
    }

    // Backward-compatible upgrade from v1.0.0 single selectedFamilyId.
    double num{};
    if (!readFamilyArray && read_number("selectedFamilyId", num) && num >= 0.0 && num <= 2147483647.0) {
        loaded.selectedFamilyIds.clear();
        const auto legacyId = static_cast<std::int32_t>(std::llround(num));
        if (legacyId > 0) {
            loaded.selectedFamilyIds.push_back(legacyId);
        }
    }

    read_toggle("scanMarkNearbyKibos", loaded.scanMarkNearbyKibos);
    read_toggle("autoSkipFieldBossCutscene", loaded.autoSkipFieldBossCutscene);
    read_toggle("onlyCurrentMap", loaded.onlyCurrentMap);
    read_toggle("showPixelIcons", loaded.showPixelIcons);
    if (read_number("maxNativeMarkers", num) && num >= static_cast<double>(kMinMaxMarkers) &&
        num <= static_cast<double>(kMaxMaxMarkers)) {
        loaded.maxNativeMarkers = static_cast<std::int32_t>(std::llround(num));
    }
    if (read_number("scanMaxMarkers", num) && num >= static_cast<double>(kMinScanMarkers) &&
        num <= static_cast<double>(kMaxScanMarkers)) {
        loaded.scanMaxMarkers = static_cast<std::int32_t>(std::llround(num));
    }

    Sanitize(loaded);
    out = std::move(loaded);
    return true;
    } catch (...) {
        return false;
    }
}

class SettingsStore final {
public:
    void Bind(const CabbirdHostApiV1* host, Settings& settings) noexcept {
        Reset();
        const cabbird::sdk::Host services(host);
        const auto cfg = services.Query<CabbirdConfigServiceV1>(
            CABBIRD_CONFIG_SERVICE_V1_ID, CABBIRD_CONFIG_SERVICE_V1_VERSION);
        const auto json = services.Query<CabbirdJsonServiceV1>(
            CABBIRD_JSON_SERVICE_V1_ID, CABBIRD_JSON_SERVICE_V1_VERSION);
        if (!cfg || cfg->struct_size < sizeof(CabbirdConfigServiceV1) || !cfg->register_schema ||
            !cfg->unregister_schema || !cfg->read || !cfg->write_atomic) {
            return;
        }
        config_ = cfg.get();
        json_ = json.get();

        const auto schema = ConfigSchemaJson();
        const CabbirdByteSpanV1 schema_bytes{
            reinterpret_cast<const std::uint8_t*>(schema.data()), schema.size()};
        if (!cabbird::sdk::Succeeded(config_->register_schema(
                config_->user, cabbird::sdk::StringView(kConfigSchemaId), kConfigSchemaVersion,
                schema_bytes, &schema_handle_))) {
            config_ = nullptr;
            json_ = nullptr;
            schema_handle_ = {};
            return;
        }
        queue_.Bind(host, config_, kConfigSchemaId, kConfigSchemaVersion);

        std::vector<std::uint8_t> buffer(2048u);
        std::uint32_t stored_version{};
        std::size_t size = buffer.size();
        auto status = config_->read(config_->user, cabbird::sdk::StringView(kConfigSchemaId),
                                    &stored_version, {buffer.data(), buffer.size()}, &size);
        if (status.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL && size > 0u && size <= 65536u) {
            buffer.resize(size);
            status = config_->read(config_->user, cabbird::sdk::StringView(kConfigSchemaId),
                                   &stored_version, {buffer.data(), buffer.size()}, &size);
        }
        if (cabbird::sdk::Succeeded(status) && size > 0u && size <= buffer.size()) {
            const std::string_view text(reinterpret_cast<const char*>(buffer.data()), size);
            if (ParseSettings(json_, text, settings) && stored_version != kConfigSchemaVersion) {
                try {
                    static_cast<void>(queue_.Queue(SerializeSettings(settings)));
                } catch (...) {}
            }
        }
    }

    bool QueueSave(const Settings& settings) noexcept {
        if (!config_) return true;
        try {
            return queue_.Queue(SerializeSettings(settings));
        } catch (...) {
            return false;
        }
    }

    bool Stop() noexcept {
        bool ok = true;
        if (config_) {
            ok = queue_.Flush();
            if (schema_handle_.id != 0u && config_->unregister_schema) {
                const auto released = config_->unregister_schema(config_->user, schema_handle_);
                if (!cabbird::sdk::Succeeded(released) && released.code != CABBIRD_STATUS_V1_NOT_FOUND) {
                    ok = false;
                }
            }
        }
        Reset();
        return ok;
    }

private:
    void Reset() noexcept {
        queue_.Reset();
        config_ = nullptr;
        json_ = nullptr;
        schema_handle_ = {};
    }

    const CabbirdConfigServiceV1* config_{};
    const CabbirdJsonServiceV1* json_{};
    CabbirdGenerationHandleV1 schema_handle_{};
    cabbird::sdk::ConfigSaveQueue queue_;
};

} // namespace kibo_tracing
