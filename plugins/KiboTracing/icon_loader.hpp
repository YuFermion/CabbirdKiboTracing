#pragma once

#include "il2cpp_runtime.hpp"

#include <cabbird/sdk/services/ui_resources.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace kibo_tracing {

struct ResolvedIcon {
    CabbirdGenerationHandleV1 handle{};
    float aspect{1.0f};
    bool ready{};
};

// Pure public SDK asynchronous Unity Sprite -> RGBA8 Cabbird texture cache.
// Render thread calls LookupOrQueue() only (no IL2CPP).
// Game thread calls Tick() and CleanupUnity() strictly inside with_runtime_v2.
// Lifecycle thread calls ReleaseAllTextures() and ReleaseFallbackGcHandles() on Stop.
class PixelIconCache final {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;

    static constexpr int kMaxOutputSize = 64;
    static constexpr int kMaxSourceSize = 2048;
    static constexpr std::size_t kMaxCachedTextures = 160u;
    static constexpr std::size_t kMaxPendingQueue = 32u;

    // Render-domain safe. Never invokes IL2CPP.
    ResolvedIcon LookupOrQueue(std::string_view primaryPath, std::string_view fallbackPath,
                               const CabbirdTextureServiceV1* textures) noexcept {
        if (primaryPath.empty() && fallbackPath.empty()) return {};
        const std::string_view key = primaryPath.empty() ? fallbackPath : primaryPath;
        const auto now = Clock::now();

        try {
            std::scoped_lock lock(mutex_);
            if (auto it = entries_.find(key); it != entries_.end()) {
                it->second.lastUsed = now;
                if (it->second.handle.id != 0u) {
                    if (textures && textures->state) {
                        CabbirdTextureStateV1 st{sizeof(st)};
                        if (cabbird::sdk::Succeeded(textures->state(textures->user, it->second.handle, &st))) {
                            if ((st.flags & CABBIRD_TEXTURE_STATE_V1_STALE_DEVICE) != 0u) {
                                staleToRelease_.push_back(it->second.handle);
                                it->second.handle = {};
                                it->second.retryAfter = TimePoint{};
                                it->second.failures = 0u;
                            } else if ((st.flags & CABBIRD_TEXTURE_STATE_V1_READY) != 0u) {
                                return {it->second.handle, it->second.aspect, true};
                            } else if ((st.flags & CABBIRD_TEXTURE_STATE_V1_FAILED) != 0u) {
                                staleToRelease_.push_back(it->second.handle);
                                it->second.handle = {};
                                it->second.retryAfter = now + std::chrono::seconds(5);
                            } else {
                                return {it->second.handle, it->second.aspect, false};
                            }
                        }
                    } else {
                        return {it->second.handle, it->second.aspect, true};
                    }
                }
                if (now < it->second.retryAfter) return {};
            }

            if (activeKey_ == key) return {};
            for (const auto& q : queue_) {
                if (q.key == key) return {};
            }
            if (queue_.size() >= kMaxPendingQueue) {
                queue_.pop_front();
            }
            queue_.push_back(Request{std::string(key), std::string(primaryPath), std::string(fallbackPath)});
        } catch (...) {}
        return {};
    }

    // Game-domain only (called on scene transition).
    void OnSceneChange(rt::Runtime& r) noexcept {
        try {
            ReleasePendingUnity(r);
            std::scoped_lock lock(mutex_);
            queue_.clear();
            activeKey_.clear();
            for (auto it = entries_.begin(); it != entries_.end();) {
                if (it->second.handle.id == 0u) {
                    it = entries_.erase(it);
                } else {
                    ++it;
                }
            }
        } catch (...) {}
    }

    // Game-domain only. Advances at most one async sprite load per frame.
    void Tick(rt::Runtime& r, const CabbirdTextureServiceV1* textures) noexcept {
        if (!textures || !textures->request || !textures->release) return;
        const auto now = Clock::now();

        // Drain any stale handles discovered on Render thread.
        std::vector<CabbirdGenerationHandleV1> toRelease;
        {
            std::scoped_lock lock(mutex_);
            toRelease.swap(staleToRelease_);
        }
        for (const auto h : toRelease) {
            if (h.id != 0u) {
                static_cast<void>(textures->release(textures->user, h));
            }
        }

        if (!pending_) {
            Request req{};
            {
                std::scoped_lock lock(mutex_);
                while (!queue_.empty()) {
                    req = std::move(queue_.front());
                    queue_.pop_front();
                    if (auto it = entries_.find(req.key);
                        it != entries_.end() && (it->second.handle.id != 0u || now < it->second.retryAfter)) {
                        req.key.clear();
                        continue;
                    }
                    activeKey_ = req.key;
                    break;
                }
            }
            if (req.key.empty()) return;

            Pending p{};
            p.key = std::move(req.key);
            if (!req.primaryPath.empty()) {
                const bool primaryAtlas = !req.primaryPath.starts_with("UI/Texture/");
                p.attempts.push_back({req.primaryPath, primaryAtlas});
                p.attempts.push_back({req.primaryPath, !primaryAtlas});
            }
            if (!req.fallbackPath.empty() && req.fallbackPath != req.primaryPath) {
                const bool fbAtlas = !req.fallbackPath.starts_with("UI/Texture/");
                p.attempts.push_back({req.fallbackPath, fbAtlas});
            }
            if (p.attempts.empty()) {
                std::scoped_lock lock(mutex_);
                activeKey_.clear();
                return;
            }
            p.deadline = now + std::chrono::milliseconds(1800);
            pending_ = std::move(p);
        }

        try {
            if (now >= pending_->deadline) {
                AdvanceAttemptOrFail(r, textures, now);
                return;
            }
            CabbirdGenerationHandleV1 uploaded{};
            float aspect = 1.0f;
            const auto outcome = AdvancePending(r, *textures, uploaded, aspect);
            if (outcome == StepResult::InProgress) return;
            if (outcome == StepResult::Succeeded && uploaded.id != 0u) {
                CompletePending(r, textures, uploaded, aspect, now);
            } else {
                AdvanceAttemptOrFail(r, textures, now);
            }
        } catch (...) {
            AdvanceAttemptOrFail(r, textures, now);
        }
    }

    // Game-domain only (OnGameStopCleanup).
    void CleanupUnity(rt::Runtime& r) noexcept {
        try {
            ReleasePendingUnity(r);
        } catch (...) {}
        if (surfaceHandle_) {
            try {
                if (auto* target = r.Api().v1.il2cpp_gchandle_get_target(surfaceHandle_)) {
                    DestroyUnityObject(r, target);
                }
            } catch (...) {}
            r.Api().v1.il2cpp_gchandle_free(std::exchange(surfaceHandle_, nullptr));
        }
        surfaceWidth_ = 0;
        surfaceHeight_ = 0;
        std::scoped_lock lock(mutex_);
        queue_.clear();
        activeKey_.clear();
    }

    // Lifecycle-domain Stop() cleanup: releases all host textures.
    void ReleaseAllTextures(const CabbirdTextureServiceV1* textures) noexcept {
        std::vector<CabbirdGenerationHandleV1> handles;
        {
            std::scoped_lock lock(mutex_);
            for (auto& kv : entries_) {
                auto& entry = kv.second;
                if (entry.handle.id != 0u) {
                    handles.push_back(std::exchange(entry.handle, CabbirdGenerationHandleV1{}));
                }
            }
            for (auto h : staleToRelease_) {
                if (h.id != 0u) handles.push_back(h);
            }
            staleToRelease_.clear();
            entries_.clear();
            queue_.clear();
            activeKey_.clear();
        }
        if (textures && textures->release) {
            for (const auto h : handles) {
                static_cast<void>(textures->release(textures->user, h));
            }
        }
    }

    // Lifecycle-domain Stop() fallback if Game stop cleanup did not run.
    void ReleaseFallbackGcHandles(const CabbirdIl2CppServiceV2* il2cpp) noexcept {
        std::vector<CabbirdIl2CppGCHandleV1> handles;
        if (pending_) {
            if (pending_->objectHandle) handles.push_back(std::exchange(pending_->objectHandle, nullptr));
            if (pending_->imageHandle) handles.push_back(std::exchange(pending_->imageHandle, nullptr));
            if (pending_->readbackHandle) handles.push_back(std::exchange(pending_->readbackHandle, nullptr));
            pending_.reset();
        }
        if (surfaceHandle_) handles.push_back(std::exchange(surfaceHandle_, nullptr));
        surfaceWidth_ = 0;
        surfaceHeight_ = 0;
        if (!handles.empty() && il2cpp && il2cpp->release_handles) {
            static_cast<void>(il2cpp->release_handles(il2cpp->user, handles.data(), handles.size()));
        }
    }

private:
    static constexpr std::string_view kGameObject = "UnityEngine.GameObject";
    static constexpr std::string_view kLImage = "Lens.Framework.UI.LImage";
    static constexpr std::string_view kLoadType = "Azur.Gameplay.UI.ELImageLoadType";
    static constexpr std::string_view kRenderTex = "UnityEngine.RenderTexture";
    static constexpr std::string_view kTexture = "UnityEngine.Texture";
    static constexpr std::string_view kReadbackReq = "UnityEngine.Rendering.AsyncGPUReadbackRequest";
    static constexpr std::string_view kTexFormat = "UnityEngine.TextureFormat";
    static constexpr std::string_view kCallback = "System.Action<UnityEngine.Rendering.AsyncGPUReadbackRequest>";

    enum class StepResult { InProgress, Succeeded, Failed };

    struct Attempt {
        std::string path;
        bool useAtlas{true};
    };

    struct Request {
        std::string key;
        std::string primaryPath;
        std::string fallbackPath;
    };

    struct CacheEntry {
        CabbirdGenerationHandleV1 handle{};
        float aspect{1.0f};
        TimePoint lastUsed{};
        TimePoint retryAfter{};
        std::size_t failures{};
    };

    struct Pending {
        std::string key;
        std::vector<Attempt> attempts;
        std::size_t attemptIndex{};
        TimePoint deadline{};
        CabbirdIl2CppGCHandleV1 objectHandle{};
        CabbirdIl2CppGCHandleV1 imageHandle{};
        CabbirdIl2CppGCHandleV1 readbackHandle{};
        float aspect{1.0f};
        int width{};
        int height{};
        int readbackRetries{};
    };

    static void DestroyUnityObject(rt::Runtime& r, rt::Object* obj) {
        if (!obj) return;
        const auto* destroy =
            r.TryMethod("UnityEngine.Object", "Destroy", "System.Void", {"UnityEngine.Object"}, true);
        if (destroy) {
            r.Invoke(destroy, nullptr, {obj});
        }
    }

    static rt::Object* RequestGpuReadback(rt::Runtime& r, rt::Object* renderTex) {
        std::int32_t mip = 0;
        auto fmt = r.Enum(kTexFormat, "RGBA32");
        const auto* reqMethod = r.Method("UnityEngine.Rendering.AsyncGPUReadback", "Request", kReadbackReq,
                                         {kTexture, "System.Int32", kTexFormat, kCallback}, true);
        return r.Invoke(reqMethod, nullptr, {renderTex, &mip, &fmt, nullptr});
    }

    void ReleasePendingHandlesOnly(rt::Runtime& r) noexcept {
        if (!pending_) return;
        const auto& api = r.Api().v1;
        if (pending_->readbackHandle) {
            api.il2cpp_gchandle_free(std::exchange(pending_->readbackHandle, nullptr));
        }
        if (pending_->imageHandle) {
            api.il2cpp_gchandle_free(std::exchange(pending_->imageHandle, nullptr));
        }
        if (pending_->objectHandle) {
            try {
                if (auto* obj = api.il2cpp_gchandle_get_target(pending_->objectHandle)) {
                    DestroyUnityObject(r, obj);
                }
            } catch (...) {}
            api.il2cpp_gchandle_free(std::exchange(pending_->objectHandle, nullptr));
        }
    }

    void ReleasePendingUnity(rt::Runtime& r) noexcept {
        if (!pending_) return;
        ReleasePendingHandlesOnly(r);
        pending_.reset();
    }

    void StartCurrentAttempt(rt::Runtime& r) {
        const auto& attempt = pending_->attempts[pending_->attemptIndex];
        auto* go = r.New(kGameObject, false);
        r.Invoke(r.Method(kGameObject, ".ctor", "System.Void", {"System.String"}), go, {r.String("KiboTracingIcon")});
        pending_->objectHandle = r.Api().v1.il2cpp_gchandle_new(go, false);
        rt::Require(pending_->objectHandle != nullptr, "Icon loader GameObject GC handle failed");

        auto* img = r.Invoke(r.Method(kGameObject, "AddComponent", "UnityEngine.Component", {"System.Type"}), go,
                             {r.SystemType(kLImage)});
        rt::Require(img != nullptr, "Icon loader LImage component unavailable");
        pending_->imageHandle = r.Api().v1.il2cpp_gchandle_new(img, false);
        rt::Require(pending_->imageHandle != nullptr, "Icon loader LImage GC handle failed");

        auto loadType = r.Enum(kLoadType, "ForceAsync");
        bool atlas = attempt.useAtlas;
        r.Invoke(r.Method(kLImage, "LoadSprite", "System.Void",
                          {"System.String", "System.Boolean", kLoadType, "System.Action"}),
                 img, {r.String(attempt.path), &atlas, &loadType, nullptr});
    }

    rt::Object* BeginReadback(rt::Runtime& r, rt::Object* sprite) {
        const auto rotation = r.Value<std::int32_t>(
            r.Invoke(r.Method("UnityEngine.Sprite", "get_packingRotation", "UnityEngine.SpritePackingRotation"),
                     sprite),
            "UnityEngine.SpritePackingRotation");
        if (rotation != r.Enum("UnityEngine.SpritePackingRotation", "None")) return nullptr;

        const auto rect = r.Value<rt::Rect>(
            r.Invoke(r.Method("UnityEngine.Sprite", "get_textureRect", "UnityEngine.Rect"), sprite),
            "UnityEngine.Rect");
        auto* texture = r.Invoke(r.Method("UnityEngine.Sprite", "get_texture", "UnityEngine.Texture2D"), sprite);
        if (!texture || !(rect.x >= 0.0f && rect.x <= 16384.0f && rect.y >= 0.0f && rect.y <= 16384.0f &&
                          rect.width >= 1.0f && rect.width <= static_cast<float>(kMaxSourceSize) &&
                          rect.height >= 1.0f && rect.height <= static_cast<float>(kMaxSourceSize))) {
            return nullptr;
        }
        const auto texW = r.Value<std::int32_t>(r.Invoke(r.Method(kTexture, "get_width", "System.Int32"), texture));
        const auto texH = r.Value<std::int32_t>(r.Invoke(r.Method(kTexture, "get_height", "System.Int32"), texture));
        if (texW <= 0 || texH <= 0 || rect.x + rect.width > static_cast<float>(texW) + 0.5f ||
            rect.y + rect.height > static_cast<float>(texH) + 0.5f) {
            return nullptr;
        }

        // Preserve pixel art native resolution up to kMaxOutputSize without redundant upscaling.
        const float scaleFit =
            (std::min)({1.0f, static_cast<float>(kMaxOutputSize) / rect.width,
                        static_cast<float>(kMaxOutputSize) / rect.height});
        pending_->width = (std::max)(1, static_cast<int>(std::lround(rect.width * scaleFit)));
        pending_->height = (std::max)(1, static_cast<int>(std::lround(rect.height * scaleFit)));
        pending_->aspect = rect.width / rect.height;

        if (surfaceHandle_ && (surfaceWidth_ != pending_->width || surfaceHeight_ != pending_->height)) {
            if (auto* old = r.Api().v1.il2cpp_gchandle_get_target(surfaceHandle_)) {
                DestroyUnityObject(r, old);
            }
            r.Api().v1.il2cpp_gchandle_free(std::exchange(surfaceHandle_, nullptr));
            surfaceWidth_ = 0;
            surfaceHeight_ = 0;
        }
        if (!surfaceHandle_) {
            auto* rtObj = r.New(kRenderTex, false);
            int w = pending_->width;
            int h = pending_->height;
            int depth = 0;
            auto rtFmt = r.Enum("UnityEngine.RenderTextureFormat", "ARGB32");
            r.Invoke(r.Method(kRenderTex, ".ctor", "System.Void",
                              {"System.Int32", "System.Int32", "System.Int32", "UnityEngine.RenderTextureFormat"}),
                     rtObj, {&w, &h, &depth, &rtFmt});
            surfaceHandle_ = r.Api().v1.il2cpp_gchandle_new(rtObj, false);
            rt::Require(surfaceHandle_ != nullptr, "Icon RenderTexture GC handle failed");
            surfaceWidth_ = w;
            surfaceHeight_ = h;
        }

        auto* target = r.Api().v1.il2cpp_gchandle_get_target(surfaceHandle_);
        rt::Require(target != nullptr, "Icon RenderTexture target unavailable");

        // Unity sprite textureRect is bottom-origin; Cabbird RGBA8 expects top-down rows.
        rt::Vec2 uvScale{rect.width / static_cast<float>(texW), -rect.height / static_cast<float>(texH)};
        rt::Vec2 uvOffset{rect.x / static_cast<float>(texW), (rect.y + rect.height) / static_cast<float>(texH)};
        const auto* blit = r.Method("UnityEngine.Graphics", "Blit", "System.Void",
                                    {kTexture, kRenderTex, "UnityEngine.Vector2", "UnityEngine.Vector2"}, true);
        const auto* getActive = r.Method(kRenderTex, "get_active", kRenderTex, {}, true);
        const auto* setActive = r.Method(kRenderTex, "set_active", "System.Void", {kRenderTex}, true);
        auto* previous = r.Invoke(getActive, nullptr);
        try {
            r.Invoke(blit, nullptr, {texture, target, &uvScale, &uvOffset});
        } catch (...) {
            r.Invoke(setActive, nullptr, {previous});
            throw;
        }
        r.Invoke(setActive, nullptr, {previous});
        return RequestGpuReadback(r, target);
    }

    StepResult AdvancePending(rt::Runtime& r, const CabbirdTextureServiceV1& textures,
                              CabbirdGenerationHandleV1& outHandle, float& outAspect) {
        if (!pending_->imageHandle) {
            StartCurrentAttempt(r);
            return StepResult::InProgress;
        }
        if (!pending_->readbackHandle) {
            auto* img = r.Api().v1.il2cpp_gchandle_get_target(pending_->imageHandle);
            if (!img) return StepResult::Failed;
            auto* sprite = r.Invoke(r.Method("UnityEngine.UI.Image", "get_sprite", "UnityEngine.Sprite"), img);
            if (!sprite) return StepResult::InProgress;
            auto* req = BeginReadback(r, sprite);
            if (!req) return StepResult::Failed;
            pending_->readbackHandle = r.Api().v1.il2cpp_gchandle_new(req, false);
            return pending_->readbackHandle ? StepResult::InProgress : StepResult::Failed;
        }

        auto* req = r.Api().v1.il2cpp_gchandle_get_target(pending_->readbackHandle);
        if (!req) return StepResult::Failed;
        if (!r.Value<bool>(r.Invoke(r.Method(kReadbackReq, "get_done", "System.Boolean"), req))) {
            return StepResult::InProgress;
        }
        if (r.Value<bool>(r.Invoke(r.Method(kReadbackReq, "get_hasError", "System.Boolean"), req))) {
            if (pending_->readbackRetries >= 2 || !surfaceHandle_) return StepResult::Failed;
            auto* target = r.Api().v1.il2cpp_gchandle_get_target(surfaceHandle_);
            if (!target) return StepResult::Failed;
            auto* retry = RequestGpuReadback(r, target);
            if (!retry) return StepResult::Failed;
            ++pending_->readbackRetries;
            r.Api().v1.il2cpp_gchandle_free(pending_->readbackHandle);
            pending_->readbackHandle = r.Api().v1.il2cpp_gchandle_new(retry, false);
            return pending_->readbackHandle ? StepResult::InProgress : StepResult::Failed;
        }

        const auto w = r.Value<std::int32_t>(r.Invoke(r.Method(kReadbackReq, "get_width", "System.Int32"), req));
        const auto h = r.Value<std::int32_t>(r.Invoke(r.Method(kReadbackReq, "get_height", "System.Int32"), req));
        const auto byteSize =
            r.Value<std::int32_t>(r.Invoke(r.Method(kReadbackReq, "get_layerDataSize", "System.Int32"), req));
        if (w <= 0 || h <= 0 || w != pending_->width || h != pending_->height ||
            static_cast<std::int64_t>(byteSize) != static_cast<std::int64_t>(w) * h * 4) {
            return StepResult::Failed;
        }
        std::int32_t layer = 0;
        const auto ptr = r.Value<std::uintptr_t>(
            r.Invoke(r.Method(kReadbackReq, "GetDataRaw", "System.IntPtr", {"System.Int32"}), req, {&layer}),
            "System.IntPtr");
        if (ptr == 0u) return StepResult::Failed;

        CabbirdTextureRequestV1 upload{sizeof(upload)};
        upload.format = CABBIRD_TEXTURE_FORMAT_V1_RGBA8;
        upload.width = static_cast<std::uint32_t>(w);
        upload.height = static_cast<std::uint32_t>(h);
        upload.encoded_bytes = {reinterpret_cast<const std::uint8_t*>(ptr), static_cast<std::size_t>(byteSize)};
        if (!cabbird::sdk::Succeeded(textures.request(textures.user, &upload, &outHandle)) || outHandle.id == 0u) {
            return StepResult::Failed;
        }
        outAspect = pending_->aspect;
        return StepResult::Succeeded;
    }

    void AdvanceAttemptOrFail(rt::Runtime& r, const CabbirdTextureServiceV1* textures, TimePoint now) noexcept {
        if (!pending_) return;
        ReleasePendingHandlesOnly(r);
        if (pending_->attemptIndex + 1u < pending_->attempts.size()) {
            ++pending_->attemptIndex;
            pending_->readbackRetries = 0;
            pending_->deadline = now + std::chrono::milliseconds(1800);
            return;
        }
        CompletePending(r, textures, CabbirdGenerationHandleV1{}, 1.0f, now);
    }

    void CompletePending(rt::Runtime& r, const CabbirdTextureServiceV1* textures, CabbirdGenerationHandleV1 handle,
                         float aspect, TimePoint now) noexcept {
        std::string key = std::move(pending_->key);
        ReleasePendingUnity(r);

        CabbirdGenerationHandleV1 evicted{};
        {
            std::scoped_lock lock(mutex_);
            activeKey_.clear();
            if (entries_.size() >= kMaxCachedTextures && !entries_.contains(key)) {
                auto oldest = std::min_element(entries_.begin(), entries_.end(), [](const auto& a, const auto& b) {
                    return a.second.lastUsed < b.second.lastUsed;
                });
                if (oldest != entries_.end()) {
                    evicted = oldest->second.handle;
                    entries_.erase(oldest);
                }
            }
            auto& entry = entries_[std::move(key)];
            if (handle.id != 0u) {
                if (entry.handle.id != 0u && entry.handle.id != handle.id) {
                    staleToRelease_.push_back(entry.handle);
                }
                entry.handle = handle;
                entry.aspect = aspect;
                entry.lastUsed = now;
                entry.retryAfter = TimePoint{};
                entry.failures = 0u;
            } else {
                constexpr std::array<int, 4> kBackoffSec{2, 6, 15, 45};
                const auto delay = kBackoffSec[(std::min)(entry.failures, kBackoffSec.size() - 1u)];
                entry.lastUsed = now;
                entry.retryAfter = now + std::chrono::seconds(delay);
                if (entry.failures + 1u < kBackoffSec.size()) ++entry.failures;
            }
        }
        if (evicted.id != 0u && textures && textures->release) {
            static_cast<void>(textures->release(textures->user, evicted));
        }
    }

    mutable std::mutex mutex_;
    std::map<std::string, CacheEntry, std::less<>> entries_;
    std::deque<Request> queue_;
    std::vector<CabbirdGenerationHandleV1> staleToRelease_;
    std::string activeKey_;

    // Game-domain only state below:
    std::optional<Pending> pending_;
    CabbirdIl2CppGCHandleV1 surfaceHandle_{};
    int surfaceWidth_{};
    int surfaceHeight_{};
};

} // namespace kibo_tracing
