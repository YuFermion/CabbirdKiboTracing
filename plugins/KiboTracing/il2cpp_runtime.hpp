#pragma once

#include <cabbird/sdk/cpp.hpp>
#include <cabbird/sdk/il2cpp.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

namespace kibo_tracing::rt {

using Object = CabbirdIl2CppObjectV1;
using ClassInfo = CabbirdIl2CppClassV1;
using MethodInfo = CabbirdMethodInfoV1;
using FieldInfo = CabbirdFieldInfoV1;
using TypeInfo = CabbirdIl2CppTypeV1;

struct Vec3 {
    float x{};
    float y{};
    float z{};
};
static_assert(sizeof(Vec3) == 12);

struct Vec2 {
    float x{};
    float y{};
};
static_assert(sizeof(Vec2) == 8);

struct Rect {
    float x{};
    float y{};
    float width{};
    float height{};
};
static_assert(sizeof(Rect) == 16);

inline bool IsFiniteVec3(const Vec3& p) noexcept {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

inline bool IsValidWorldPos(const Vec3& p) noexcept {
    return IsFiniteVec3(p) && (p.x != 0.0f || p.y != 0.0f || p.z != 0.0f) &&
           std::fabs(p.x) < 1.0e6f && std::fabs(p.y) < 1.0e6f && std::fabs(p.z) < 1.0e6f;
}

inline double SqDistance(const Vec3& a, const Vec3& b) noexcept {
    const double dx = static_cast<double>(a.x) - static_cast<double>(b.x);
    const double dy = static_cast<double>(a.y) - static_cast<double>(b.y);
    const double dz = static_cast<double>(a.z) - static_cast<double>(b.z);
    return dx * dx + dy * dy + dz * dz;
}

inline double SqDistanceToPlayer(const Vec3& p, const double player[3]) noexcept {
    const double dx = static_cast<double>(p.x) - player[0];
    const double dy = static_cast<double>(p.y) - player[1];
    const double dz = static_cast<double>(p.z) - player[2];
    return dx * dx + dy * dy + dz * dz;
}

inline void Require(bool condition, std::string_view reason) {
    if (!condition) throw std::runtime_error(std::string(reason));
}

inline std::string Canonical(std::string_view name) {
    std::string result(name);
    for (char& ch : result) {
        if (ch == '+' || ch == '/') ch = '.';
    }
    return result;
}

template <class T>
constexpr std::string_view ScalarName() {
    if constexpr (std::is_same_v<T, bool>) return "System.Boolean";
    else if constexpr (std::is_same_v<T, std::int8_t>) return "System.SByte";
    else if constexpr (std::is_same_v<T, std::uint8_t>) return "System.Byte";
    else if constexpr (std::is_same_v<T, std::int16_t>) return "System.Int16";
    else if constexpr (std::is_same_v<T, std::uint16_t>) return "System.UInt16";
    else if constexpr (std::is_same_v<T, std::int32_t>) return "System.Int32";
    else if constexpr (std::is_same_v<T, std::uint32_t>) return "System.UInt32";
    else if constexpr (std::is_same_v<T, std::int64_t>) return "System.Int64";
    else if constexpr (std::is_same_v<T, std::uint64_t>) return "System.UInt64";
    else if constexpr (std::is_same_v<T, float>) return "System.Single";
    else if constexpr (std::is_same_v<T, double>) return "System.Double";
    else return {};
}

struct FieldShape {
    ClassInfo* owner{};
    std::string name;
    std::size_t size{};
    bool reference{};
    bool is_static{};
};

// Runtime-owned metadata cache only. Never stores managed object pointers.
struct Cache {
    std::map<std::string, ClassInfo*, std::less<>> classes;
    std::map<std::tuple<ClassInfo*, std::string, std::string, std::vector<std::string>, bool>, const MethodInfo*> methods;
    std::map<std::tuple<ClassInfo*, std::string, std::string, bool>, FieldInfo*> fields;
    std::map<FieldInfo*, FieldShape> field_shapes;

    void Clear() {
        classes.clear();
        methods.clear();
        fields.clear();
        field_shapes.clear();
    }
};

// Borrowed strictly inside a single synchronous Game-domain with_runtime_v2 callback.
class Runtime final {
public:
    explicit Runtime(const CabbirdIl2CppApiV2& api, Cache* cache = nullptr)
        : api_(api), cache_(cache ? *cache : local_cache_) {
        Require(api.struct_size >= sizeof(api) && api.api_version == 2u &&
                    api.v1.struct_size >= sizeof(api.v1) && api.v1.api_version == 1u,
                "IL2CPP API v2 is unavailable");
        const auto& v = api.v1;
        Require(v.il2cpp_domain_get && v.il2cpp_domain_get_assemblies && v.il2cpp_assembly_get_image &&
                    v.il2cpp_class_from_name && v.il2cpp_class_get_parent && v.il2cpp_class_get_type &&
                    v.il2cpp_class_get_field_from_name && v.il2cpp_class_is_assignable_from &&
                    v.il2cpp_field_get_type && v.il2cpp_field_get_value && v.il2cpp_field_static_get_value &&
                    v.il2cpp_field_get_flags && v.il2cpp_class_get_methods && v.il2cpp_method_get_name &&
                    v.il2cpp_method_get_param && v.il2cpp_method_get_param_count &&
                    v.il2cpp_method_get_return_type && v.il2cpp_method_get_flags && v.il2cpp_type_get_name &&
                    v.il2cpp_type_get_object && v.il2cpp_object_get_class && v.il2cpp_runtime_invoke &&
                    v.il2cpp_object_unbox && v.il2cpp_gchandle_new && v.il2cpp_gchandle_get_target &&
                    v.il2cpp_gchandle_free && v.il2cpp_free && api.il2cpp_object_new &&
                    api.il2cpp_field_set_value && api.il2cpp_array_new && api.il2cpp_class_is_valuetype &&
                    api.il2cpp_class_is_enum && api.il2cpp_class_value_size && api.il2cpp_class_instance_size &&
                    api.il2cpp_class_from_type && api.il2cpp_field_get_offset && api.il2cpp_method_get_class &&
                    api.il2cpp_type_is_byref && api.il2cpp_object_get_virtual_method,
                "IL2CPP API v2 function table is incomplete");
    }

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    ~Runtime() {
        for (auto handle : owned_) {
            api_.v1.il2cpp_gchandle_free(handle);
        }
    }

    [[nodiscard]] const CabbirdIl2CppApiV2& Api() const noexcept { return api_; }
    [[nodiscard]] cabbird::sdk::il2cpp::Context View() const { return cabbird::sdk::il2cpp::Context(api_.v1); }

    [[nodiscard]] std::string TypeName(const TypeInfo* type) const { return View().TypeName(type); }
    [[nodiscard]] std::string TypeName(Object* object) const {
        return object ? TypeName(api_.v1.il2cpp_class_get_type(api_.v1.il2cpp_object_get_class(object)))
                      : std::string{};
    }

    [[nodiscard]] ClassInfo* ClassOf(Object* object) const {
        return object ? api_.v1.il2cpp_object_get_class(object) : nullptr;
    }

    [[nodiscard]] bool Is(Object* object, ClassInfo* type) const {
        return object && type &&
               api_.v1.il2cpp_class_is_assignable_from(type, api_.v1.il2cpp_object_get_class(object));
    }

    Object* Keep(Object* object) {
        if (!object) return nullptr;
        const auto handle = api_.v1.il2cpp_gchandle_new(object, false);
        Require(handle != nullptr, "Managed GC handle allocation failed");
        try {
            owned_.push_back(handle);
        } catch (...) {
            api_.v1.il2cpp_gchandle_free(handle);
            throw;
        }
        return object;
    }

    ClassInfo* TryClass(std::string_view full) {
        const auto key = Canonical(full);
        if (auto found = cache_.classes.find(key); found != cache_.classes.end()) return found->second;
        std::size_t count{};
        auto* domain = api_.v1.il2cpp_domain_get();
        if (!domain) return nullptr;
        const auto** assemblies = api_.v1.il2cpp_domain_get_assemblies(domain, &count);
        if (!assemblies || count > 4096u) return nullptr;

        const auto dot = full.rfind('.');
        const std::string ns(dot == full.npos ? "" : full.substr(0, dot));
        const std::string name(full.substr(dot == full.npos ? 0 : dot + 1));

        ClassInfo* selected{};
        for (std::size_t i{}; i < count; ++i) {
            const auto* image = api_.v1.il2cpp_assembly_get_image(assemblies[i]);
            if (!image) continue;
            auto* candidate = api_.v1.il2cpp_class_from_name(image, ns.c_str(), name.c_str());
            if (!candidate) continue;
            if (Canonical(TypeName(api_.v1.il2cpp_class_get_type(candidate))) != key) continue;
            Require(!selected || selected == candidate, "Managed type is ambiguous: " + key);
            selected = candidate;
        }
        if (!selected && api_.il2cpp_image_get_class_count && api_.il2cpp_image_get_class) {
            for (std::size_t i{}; i < count; ++i) {
                const auto* image = api_.v1.il2cpp_assembly_get_image(assemblies[i]);
                if (!image) continue;
                const auto classes = api_.il2cpp_image_get_class_count(image);
                if (classes > 1000000u) continue;
                for (std::size_t j{}; j < classes; ++j) {
                    auto* candidate = api_.il2cpp_image_get_class(image, j);
                    if (!candidate) continue;
                    if (Canonical(TypeName(api_.v1.il2cpp_class_get_type(candidate))) != key) continue;
                    Require(!selected || selected == candidate, "Managed type is ambiguous: " + key);
                    selected = candidate;
                }
            }
        }
        if (selected) cache_.classes.emplace(key, selected);
        return selected;
    }

    ClassInfo* Class(std::string_view full) {
        auto* cls = TryClass(full);
        Require(cls != nullptr, "Managed type unavailable: " + Canonical(full));
        return cls;
    }

    bool Matches(const TypeInfo* type, std::string_view expected) const {
        if (!type) return false;
        if (expected == "@any") return true;
        if (expected == "@ref" || expected == "@value" || expected == "@enum32") {
            if (api_.il2cpp_type_is_byref(type)) return false;
            auto* cls = api_.il2cpp_class_from_type(type);
            if (!cls) return false;
            if (expected == "@ref") return !api_.il2cpp_class_is_valuetype(cls);
            if (expected == "@value") return api_.il2cpp_class_is_valuetype(cls);
            if (!api_.il2cpp_class_is_enum(cls)) return false;
            auto* underlying = api_.v1.il2cpp_class_get_field_from_name(cls, "value__");
            return underlying && TypeName(api_.v1.il2cpp_field_get_type(underlying)) == "System.Int32";
        }
        return Canonical(TypeName(type)) == Canonical(expected) &&
               api_.il2cpp_type_is_byref(type) == expected.ends_with('&');
    }

    const MethodInfo* TryMethod(ClassInfo* cls, std::string_view name, std::string_view result,
                                std::initializer_list<std::string_view> parameters = {},
                                bool is_static = false) {
        if (!cls) return nullptr;
        std::vector<std::string> args;
        args.reserve(parameters.size());
        for (auto type : parameters) args.emplace_back(type);
        const auto key = std::make_tuple(cls, std::string(name), std::string(result), args, is_static);
        if (auto found = cache_.methods.find(key); found != cache_.methods.end()) return found->second;

        const MethodInfo* selected{};
        for (auto* owner = cls; owner && !selected;
             owner = (name == ".ctor" || name == ".cctor") ? nullptr : api_.v1.il2cpp_class_get_parent(owner)) {
            void* iterator{};
            while (const auto* method = api_.v1.il2cpp_class_get_methods(owner, &iterator)) {
                const char* actual = api_.v1.il2cpp_method_get_name(method);
                if (!actual || actual != name ||
                    api_.v1.il2cpp_method_get_param_count(method) != args.size() ||
                    !Matches(api_.v1.il2cpp_method_get_return_type(method), result)) {
                    continue;
                }
                std::uint32_t impl{};
                if (bool(api_.v1.il2cpp_method_get_flags(method, &impl) & 0x10u) != is_static) continue;
                bool match = true;
                for (std::uint32_t i{}; i < static_cast<std::uint32_t>(args.size()); ++i) {
                    if (!Matches(api_.v1.il2cpp_method_get_param(method, i), args[i])) {
                        match = false;
                        break;
                    }
                }
                if (!match) continue;
                Require(!selected, "Managed method is ambiguous: " + std::string(name));
                selected = method;
            }
        }
        if (selected) cache_.methods.emplace(key, selected);
        return selected;
    }

    const MethodInfo* TryMethod(std::string_view type, std::string_view name, std::string_view result,
                                std::initializer_list<std::string_view> parameters = {},
                                bool is_static = false) {
        auto* cls = TryClass(type);
        return cls ? TryMethod(cls, name, result, parameters, is_static) : nullptr;
    }

    const MethodInfo* Method(ClassInfo* cls, std::string_view name, std::string_view result,
                             std::initializer_list<std::string_view> parameters = {},
                             bool is_static = false) {
        const auto* method = TryMethod(cls, name, result, parameters, is_static);
        Require(method != nullptr, "Managed method unavailable: " + std::string(name));
        return method;
    }

    const MethodInfo* Method(std::string_view type, std::string_view name, std::string_view result,
                             std::initializer_list<std::string_view> parameters = {},
                             bool is_static = false) {
        return Method(Class(type), name, result, parameters, is_static);
    }

    FieldInfo* TryField(ClassInfo* cls, std::string_view name, std::string_view type, bool is_static = false) {
        if (!cls) return nullptr;
        const auto key = std::make_tuple(cls, std::string(name), std::string(type), is_static);
        if (auto found = cache_.fields.find(key); found != cache_.fields.end()) return found->second;
        const std::string owned(name);
        for (auto* owner = cls; owner; owner = api_.v1.il2cpp_class_get_parent(owner)) {
            auto* field = api_.v1.il2cpp_class_get_field_from_name(owner, owned.c_str());
            if (!field) continue;
            if (bool(api_.v1.il2cpp_field_get_flags(field) & 0x10u) != is_static ||
                !Matches(api_.v1.il2cpp_field_get_type(field), type)) {
                return nullptr;
            }
            auto* declaring = owner;
            while (auto* parent = api_.v1.il2cpp_class_get_parent(declaring)) {
                if (api_.v1.il2cpp_class_get_field_from_name(parent, owned.c_str()) != field) break;
                declaring = parent;
            }
            auto* value_class = api_.il2cpp_class_from_type(api_.v1.il2cpp_field_get_type(field));
            if (!value_class || api_.il2cpp_type_is_byref(api_.v1.il2cpp_field_get_type(field))) return nullptr;
            const bool reference = !api_.il2cpp_class_is_valuetype(value_class);
            std::uint32_t alignment{};
            const auto value_size =
                reference ? sizeof(void*)
                          : static_cast<std::size_t>(api_.il2cpp_class_value_size(value_class, &alignment));
            if (value_size == 0u || value_size > 1024u * 1024u) return nullptr;
            if (!is_static) {
                const auto instance_size = api_.il2cpp_class_instance_size(declaring);
                const auto offset = api_.il2cpp_field_get_offset(field);
                if (instance_size <= 0 || offset > static_cast<std::size_t>(instance_size) ||
                    value_size > static_cast<std::size_t>(instance_size) - offset) {
                    return nullptr;
                }
            }
            cache_.field_shapes[field] = {declaring, owned, value_size, reference, is_static};
            cache_.fields.emplace(key, field);
            return field;
        }
        return nullptr;
    }

    FieldInfo* TryField(std::string_view owner, std::string_view name, std::string_view type,
                        bool is_static = false) {
        auto* cls = TryClass(owner);
        return cls ? TryField(cls, name, type, is_static) : nullptr;
    }

    FieldInfo* Field(ClassInfo* cls, std::string_view name, std::string_view type, bool is_static = false) {
        auto* field = TryField(cls, name, type, is_static);
        Require(field != nullptr, "Managed field unavailable: " + std::string(name));
        return field;
    }

    FieldInfo* Field(std::string_view owner, std::string_view name, std::string_view type,
                     bool is_static = false) {
        return Field(Class(owner), name, type, is_static);
    }

    void* Payload(Object* boxed, std::size_t expected_size = 0u) const {
        Require(boxed != nullptr, "Managed value is null");
        auto* cls = api_.v1.il2cpp_object_get_class(boxed);
        Require(cls && api_.il2cpp_class_is_valuetype(cls), "Managed object is not a value type");
        std::uint32_t alignment{};
        const auto size = api_.il2cpp_class_value_size(cls, &alignment);
        auto* payload = api_.v1.il2cpp_object_unbox(boxed);
        Require(size > 0 && alignment != 0u && payload != nullptr &&
                    (reinterpret_cast<std::uintptr_t>(payload) % alignment) == 0u &&
                    (expected_size == 0u || static_cast<std::size_t>(size) == expected_size),
                "Managed value storage mismatch");
        return payload;
    }

    template <class T>
    T Value(Object* boxed, std::string_view expected = ScalarName<T>()) const {
        static_assert(std::is_trivially_copyable_v<T>);
        Require(!expected.empty() && boxed != nullptr &&
                    ScalarCompatible<T>(
                        api_.v1.il2cpp_class_get_type(api_.v1.il2cpp_object_get_class(boxed)), expected),
                "Managed scalar type mismatch");
        T result{};
        std::memcpy(&result, Payload(boxed, sizeof(T)), sizeof(T));
        return result;
    }

    Object* Invoke(const MethodInfo* method, Object* object, std::span<void* const> arguments) {
        Require(method != nullptr && api_.v1.il2cpp_method_get_param_count(method) == arguments.size(),
                "Managed invocation argument count mismatch");
        std::uint32_t impl{};
        const auto flags = api_.v1.il2cpp_method_get_flags(method, &impl);
        const auto method_name = [&] {
            return TypeName(api_.v1.il2cpp_class_get_type(api_.il2cpp_method_get_class(method))) + "." +
                   api_.v1.il2cpp_method_get_name(method);
        };
        void* receiver = object;
        if ((flags & 0x10u) == 0u) {
            if (!object) throw std::runtime_error("Managed receiver is null: " + method_name());
            auto* declaring = api_.il2cpp_method_get_class(method);
            if (!declaring || !Is(object, declaring)) {
                throw std::runtime_error("Managed receiver mismatch: " + method_name());
            }
            if ((flags & 0x40u) != 0u) {
                method = api_.il2cpp_object_get_virtual_method(object, method);
                Require(method != nullptr, "Managed virtual implementation unavailable");
                declaring = api_.il2cpp_method_get_class(method);
            }
            if (api_.il2cpp_class_is_valuetype(declaring)) receiver = Payload(object);
        }
        Object* result{};
        Object* exception{};
        const bool ok = View().Invoke(method, static_cast<Object*>(receiver),
                                      arguments.empty() ? nullptr : const_cast<void**>(arguments.data()),
                                      &result, &exception);
        if (!ok) {
            auto detail = "Managed invocation failed: " + method_name();
            if (exception) {
                Keep(exception);
                detail += " (" + TypeName(exception) + ")";
                try {
                    if (auto* field = TryField(ClassOf(exception), "_message", "System.String")) {
                        if (auto msg = View().ReadString(Read<Object*>(exception, field)); msg && !msg->empty()) {
                            detail += ": " + *msg;
                        }
                    }
                } catch (...) {}
            }
            throw std::runtime_error(detail);
        }
        return Keep(result);
    }

    Object* Invoke(const MethodInfo* method, Object* object = nullptr,
                   std::initializer_list<void*> arguments = {}) {
        return Invoke(method, object, std::span<void* const>(arguments.begin(), arguments.size()));
    }

    template <class T>
    T Read(Object* object, FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && Is(object, shape.owner) && shape.size == sizeof(T) &&
                    shape.reference == std::is_same_v<T, Object*>,
                "Managed field read mismatch");
        if constexpr (!std::is_same_v<T, Object*>) {
            Require(ScalarName<T>().empty() ||
                        ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()),
                    "Managed field scalar mismatch");
        }
        T value{};
        api_.v1.il2cpp_field_get_value(object, field, &value);
        if constexpr (std::is_same_v<T, Object*>) Keep(value);
        return value;
    }

    template <class T>
    T Read(Object* object, std::string_view name, std::string_view type) {
        Require(object != nullptr, "Managed field owner is null");
        return Read<T>(object, Field(ClassOf(object), name, type));
    }

    template <class T>
    T Static(FieldInfo* field) {
        const auto& shape = Shape(field);
        Require(shape.is_static && shape.size == sizeof(T) && shape.reference == std::is_same_v<T, Object*>,
                "Managed static field read mismatch");
        if constexpr (!std::is_same_v<T, Object*>) {
            Require(ScalarName<T>().empty() ||
                        ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()),
                    "Managed static scalar mismatch");
        }
        T value{};
        api_.v1.il2cpp_field_static_get_value(field, &value);
        if constexpr (std::is_same_v<T, Object*>) Keep(value);
        return value;
    }

    Object* Ref(Object* owner, std::string_view name, std::string_view type = "@ref") {
        return Read<Object*>(owner, name, type);
    }

    template <class T>
    void Set(Object* object, FieldInfo* field, T value) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && Is(object, shape.owner) && !shape.reference &&
                    shape.size == sizeof(T),
                "Managed field write mismatch");
        Require(ScalarName<T>().empty() ||
                    ScalarCompatible<T>(api_.v1.il2cpp_field_get_type(field), ScalarName<T>()),
                "Managed field scalar write mismatch");
        api_.il2cpp_field_set_value(object, field, &value);
    }

    template <class T>
    void Set(Object* object, std::string_view name, std::string_view type, T value) {
        Require(object != nullptr, "Managed field owner is null");
        Set(object, Field(ClassOf(object), name, type), value);
    }

    void SetRef(Object* object, FieldInfo* field, Object* value) {
        const auto& shape = Shape(field);
        Require(object && !shape.is_static && shape.reference && Is(object, shape.owner),
                "Managed reference field write mismatch");
        auto* expected = api_.il2cpp_class_from_type(api_.v1.il2cpp_field_get_type(field));
        Require(!value || Is(value, expected), "Managed reference assignment mismatch");
        api_.il2cpp_field_set_value(object, field, value);
    }

    void SetRef(Object* object, std::string_view name, std::string_view type, Object* value) {
        Require(object != nullptr, "Managed field owner is null");
        SetRef(object, Field(ClassOf(object), name, type), value);
    }

    std::int32_t Enum(std::string_view type, std::string_view name) {
        auto* cls = Class(type);
        Require(Matches(api_.v1.il2cpp_class_get_type(cls), "@enum32"), "Managed enum is not Int32");
        return Static<std::int32_t>(Field(cls, name, type, true));
    }

    std::optional<std::int32_t> TryEnum(std::string_view type, std::string_view name) {
        auto* cls = TryClass(type);
        if (!cls || !Matches(api_.v1.il2cpp_class_get_type(cls), "@enum32")) return std::nullopt;
        auto* field = TryField(cls, name, type, true);
        if (!field) return std::nullopt;
        return Static<std::int32_t>(field);
    }

    Object* New(ClassInfo* cls, bool construct = true) {
        Require(cls != nullptr, "Managed allocation class is null");
        auto* object = Keep(api_.il2cpp_object_new(cls));
        Require(object != nullptr, "Managed allocation failed");
        if (construct) Invoke(Method(cls, ".ctor", "System.Void"), object);
        return object;
    }

    Object* New(std::string_view type, bool construct = true) { return New(Class(type), construct); }

    Object* String(std::string_view value) {
        Require(api_.il2cpp_string_new_len != nullptr && value.size() <= UINT32_MAX,
                "Managed string API unavailable");
        auto* result = Keep(api_.il2cpp_string_new_len(value.data(), static_cast<std::uint32_t>(value.size())));
        Require(result != nullptr, "Managed string allocation failed");
        return result;
    }

    Object* SystemType(ClassInfo* type) {
        Require(type != nullptr, "Managed reflection class is null");
        auto* result = Keep(api_.v1.il2cpp_type_get_object(api_.v1.il2cpp_class_get_type(type)));
        Require(result != nullptr, "Managed reflection type unavailable");
        return result;
    }

    Object* SystemType(std::string_view type) { return SystemType(Class(type)); }

    Object* Array(ClassInfo* element, std::size_t count) {
        Require(element != nullptr && count <= 1000000u, "Managed array size is invalid");
        auto* value = Keep(api_.il2cpp_array_new(element, count));
        Require(value != nullptr, "Managed array allocation failed");
        return value;
    }

    Object* ArrayGet(Object* array, std::size_t index) {
        Require(array && api_.v1.il2cpp_array_length && index < api_.v1.il2cpp_array_length(array) &&
                    index <= static_cast<std::size_t>(INT32_MAX),
                "Managed array index is invalid");
        auto i = static_cast<std::int32_t>(index);
        return Invoke(Method("System.Array", "GetValue", "System.Object", {"System.Int32"}), array, {&i});
    }

    std::vector<Object*> Items(Object* collection, std::size_t maximum = 100000u) {
        std::vector<Object*> result;
        if (!collection) return result;
        Keep(collection);
        auto* cls = ClassOf(collection);
        const auto name = TypeName(collection);
        if (name.ends_with("[]")) {
            Require(api_.v1.il2cpp_array_length != nullptr, "Managed array API unavailable");
            const auto count = api_.v1.il2cpp_array_length(collection);
            Require(count <= maximum, "Managed array exceeds limit");
            result.reserve(count);
            for (std::uint32_t i{}; i < count; ++i) result.push_back(ArrayGet(collection, i));
            return result;
        }
        if (const auto* values = TryMethod(cls, "get_Values", "@ref")) {
            return Items(Invoke(values, collection), maximum);
        }
        auto* iterator = Invoke(
            Method("System.Collections.IEnumerable", "GetEnumerator", "System.Collections.IEnumerator"),
            collection);
        Require(iterator != nullptr, "Managed enumerator is null");
        const auto* next = Method("System.Collections.IEnumerator", "MoveNext", "System.Boolean");
        const auto* current = Method("System.Collections.IEnumerator", "get_Current", "System.Object");
        const auto* dispose = Is(iterator, Class("System.IDisposable"))
                                  ? Method("System.IDisposable", "Dispose", "System.Void")
                                  : nullptr;
        try {
            while (Value<bool>(Invoke(next, iterator))) {
                Require(result.size() < maximum, "Managed enumeration exceeds limit");
                result.push_back(Invoke(current, iterator));
            }
        } catch (...) {
            if (dispose) {
                try {
                    Invoke(dispose, iterator);
                } catch (...) {}
            }
            throw;
        }
        if (dispose) Invoke(dispose, iterator);
        return result;
    }

    std::vector<std::int32_t> CopyIntList(Object* list, std::size_t maximum = 100000u) {
        if (!list) return {};
        auto* cls = ClassOf(list);
        const auto count = Value<std::int32_t>(Invoke(Method(cls, "get_Count", "System.Int32"), list));
        if (count <= 0) return {};
        Require(static_cast<std::size_t>(count) <= maximum, "Managed int list exceeds limit");
        if (const auto* copyTo = TryMethod(cls, "CopyTo", "System.Void", {"System.Int32[]", "System.Int32"})) {
            if (const auto* marshalCopy = TryMethod(
                    "System.Runtime.InteropServices.Marshal", "Copy", "System.Void",
                    {"System.Int32[]", "System.Int32", "System.IntPtr", "System.Int32"}, true)) {
                auto* arr = Array(Class("System.Int32"), static_cast<std::size_t>(count));
                std::int32_t start{};
                Invoke(copyTo, list, {arr, &start});
                std::vector<std::int32_t> out(static_cast<std::size_t>(count));
                auto dst = reinterpret_cast<std::uintptr_t>(out.data());
                std::int32_t n = count;
                Invoke(marshalCopy, nullptr, {arr, &start, &dst, &n});
                return out;
            }
        }
        std::vector<std::int32_t> out;
        out.reserve(static_cast<std::size_t>(count));
        const auto* getItem = Method(cls, "get_Item", "System.Int32", {"System.Int32"});
        for (std::int32_t i{}; i < count; ++i) {
            out.push_back(Value<std::int32_t>(Invoke(getItem, list, {&i})));
        }
        return out;
    }

    std::vector<std::int32_t> TableIds(std::string_view table_type, std::size_t maximum = 100000u) {
        bool optional = false;
        const auto* getInst = TryMethod(table_type, "GetInstance", table_type, {"System.Boolean"}, true);
        if (!getInst) return {};
        auto* table = Invoke(getInst, nullptr, {&optional});
        if (!table) return {};
        const auto* getKeys = TryMethod(ClassOf(table), "GetKeysEnumerator", "@value");
        if (!getKeys) return {};
        auto* enumerator = Invoke(getKeys, table);
        if (!enumerator) return {};
        auto* enumCls = ClassOf(enumerator);
        const auto* next = Method(enumCls, "MoveNext", "System.Boolean");
        const auto* current = Method(enumCls, "get_Current", "System.Int32");
        const auto* dispose = Is(enumerator, Class("System.IDisposable"))
                                  ? Method("System.IDisposable", "Dispose", "System.Void")
                                  : nullptr;
        std::vector<std::int32_t> ids;
        try {
            while (Value<bool>(Invoke(next, enumerator))) {
                Require(ids.size() < maximum, "Game table key count exceeds limit");
                ids.push_back(Value<std::int32_t>(Invoke(current, enumerator)));
            }
        } catch (...) {
            if (dispose) {
                try {
                    Invoke(dispose, enumerator);
                } catch (...) {}
            }
            throw;
        }
        if (dispose) Invoke(dispose, enumerator);
        return ids;
    }

    Object* TableRow(std::string_view table_type, std::string_view row_type, std::int32_t id) {
        if (const auto* getter = TryMethod(table_type, "GetData", row_type, {"System.Int32"}, true)) {
            return Invoke(getter, nullptr, {&id});
        }
        if (const auto* getter = TryMethod(table_type, "GetData", row_type, {"System.Int32", "System.Boolean"}, true)) {
            bool printError = false;
            return Invoke(getter, nullptr, {&id, &printError});
        }
        return nullptr;
    }

    std::string ReadLangString(Object* row, std::string_view getter_name = "get_name") {
        if (!row) return {};
        const auto* getter = TryMethod(ClassOf(row), getter_name, "Lens.Gameplay.Modules.BigWorld.Config.LangString");
        if (!getter) return {};
        auto* lang = Invoke(getter, row);
        if (!lang) return {};
        const auto* valMethod = TryMethod(ClassOf(lang), "get_value", "System.String");
        if (!valMethod) return {};
        auto* str = Invoke(valMethod, lang);
        return str ? View().ReadString(str, 512u).value_or(std::string{}) : std::string{};
    }

    std::string ReadStringArrayFirst(Object* row, std::string_view getter_name) {
        if (!row || !api_.v1.il2cpp_array_length) return {};
        const auto* getter = TryMethod(ClassOf(row), getter_name, "System.String[]");
        if (!getter) return {};
        auto* arr = Invoke(getter, row);
        if (!arr || api_.v1.il2cpp_array_length(arr) == 0u) return {};
        auto* elem = ArrayGet(arr, 0u);
        return elem ? View().ReadString(elem, 512u).value_or(std::string{}) : std::string{};
    }

private:
    template <class T>
    bool ScalarCompatible(const TypeInfo* type, std::string_view expected) const {
        return Matches(type, expected) ||
               (std::is_same_v<T, std::int32_t> && expected == "System.Int32" && Matches(type, "@enum32"));
    }

    const FieldShape& Shape(FieldInfo* field) const {
        const auto found = cache_.field_shapes.find(field);
        Require(found != cache_.field_shapes.end(), "Managed field was not resolved by this runtime cache");
        return found->second;
    }

    const CabbirdIl2CppApiV2& api_;
    Cache local_cache_;
    Cache& cache_;
    std::vector<CabbirdIl2CppGCHandleV1> owned_;
};

} // namespace kibo_tracing::rt
