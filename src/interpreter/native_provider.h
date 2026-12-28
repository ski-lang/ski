#ifndef SKI_NATIVE_PROVIDER_H
#define SKI_NATIVE_PROVIDER_H

#include "aot_provider.h"
#include "bytecode.h"
#include "ipc_native_protocol.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace ski {
namespace aot {

/* Stable 64-bit fingerprint of the normalized semantic BytecodeIr descriptor,
 * used to match a compiled native entry at runtime.  Finalized Protos cache
 * their fingerprint and default-layout code_id. */
std::uint64_t bytecode_ir_fingerprint(const ski::bc::BytecodeIr &ir);
/* Cached code_id for a finalized BytecodeIr with the default/empty layout. */
ski::ipc::CodeId bytecode_ir_identity_code_id(const ski::bc::BytecodeIr &ir);
/* Normalized semantic byte stream shared by fingerprint and code_id. */
std::string bytecode_ir_semantic_descriptor(const ski::bc::BytecodeIr &ir,
                                      const ski::ipc::ProtoLayout *layout = nullptr);
/* Capture closure/default/pattern layout owned by a function_code. */
bool capture_function_layout(const function_code &code,
                             ski::ipc::ProtoLayout &out);
/* Cached layout-qualified identity for a function_code-owned BytecodeIr body. */
bool function_code_identity(const function_code &code,
                            const ski::bc::BytecodeIr &body,
                            ski::ipc::CodeId &out);

class native_provider;

/*
 * Native execution state that belongs to one fiber.  The runtime keeps the
 * running fiber's copy in thread-local storage; fiber switches swap it with
 * the suspended fiber's saved copy.
 */
struct native_thread_state {
    std::vector<void *> frames;
    void *def = nullptr;
    const void *ir = nullptr;
    bool top_level = false;
    const std::string *private_package = nullptr;
    std::string package_name;
    std::string source_name;
};
void native_thread_state_swap(native_thread_state &state);

/* Sets the BytecodeIr / function definition visible to helpers for the duration
 * of a native call (or a direct probe invocation). */
class native_call_scope {
  public:
    native_call_scope(const ski::bc::BytecodeIr *ir, function_def *def,
                      bool top_level = false);
    ~native_call_scope();
    native_call_scope(const native_call_scope &) = delete;
    native_call_scope &operator=(const native_call_scope &) = delete;

  private:
    const ski::bc::BytecodeIr *saved_proto_ = nullptr;
    function_def *saved_def_ = nullptr;
    bool saved_top_level_ = false;
    const std::string *saved_private_package_ = nullptr;
    /* Only allocate a saved name on cross-package/source calls; the common
     * same-scope call path stays allocation-free. */
    std::string *saved_package_name_ = nullptr;
    std::string *saved_source_name_ = nullptr;
    bool changed_package_ = false;
    bool changed_source_ = false;
};

/* Execute a BytecodeIr through the active provider when it has an entry.
 * `handled` is false when the caller should use the VM instead. */
struct value_t *execute_native_proto(const ski::bc::BytecodeIr &ir,
                                     struct value_t **args,
                                     std::size_t argc, bool top_level,
                                     bool &handled);

/* Provider consulted by the call path on this thread. */
void set_active_native_provider(native_provider *provider);
/* Release thread-local values cached by native helpers.  Worker threads call
 * this before value_runtime_thread_shutdown() so pooled value wrappers are
 * flushed by the normal thread cleanup instead of leaking. */
void clear_literal_string_cache();
native_provider *active_native_provider();
/* Number of calls that actually entered native code. */
void note_native_call();
std::uint64_t native_call_count();

/* Consult the active provider for a plain function call.  On a hit `handled`
 * is set and the owned native result is returned; the caller keeps ownership
 * of callee and args. */
struct value_t *try_native_call(
    struct value_t *callee, struct value_t *const *args, std::size_t argc,
    const std::vector<std::shared_ptr<const struct type_constraint>>
        *type_args,
    bool &handled, bool allow_generator = false);

/* Call metadata reconstructed from the provider manifest.  The receiver can
 * build a transferred function from this without decoding the local image's
 * BytecodeIr payloads. */
struct native_metadata_function {
    std::string name;
    ski::bc::BytecodeIrPtr ir;
    std::vector<ski::bc::BytecodeIrPtr> defaults;
    ski::bc::BytecodeIrPtr pattern_proto;
    std::vector<std::uint32_t> pattern_roots;
    std::vector<std::uint32_t> upvalue_slots;
};

/*
 * Loads a native code provider (a shared library built from LLVM IR) and
 * owns the helper table handed to it.  The provider is an optional runtime
 * optimization: a failed load leaves the caller on the BytecodeIr path.
 */
class native_provider {
  public:
    native_provider() = default;
    ~native_provider();

    native_provider(const native_provider &) = delete;
    native_provider &operator=(const native_provider &) = delete;

    bool load(const std::string &path, std::string &error);
    /* Materialize an in-memory provider next to the temporary directory and
     * load it.  The file is removed on unload. */
    bool load_from_bytes(const std::string &bytes, std::string &error);
    /* Attach a provider object linked directly into the current library /
     * executable (no dlopen / temporary file). */
    bool attach_static(const ski_aot_entry_table *entries,
                       const ski_aot_manifest *manifest,
                       std::string &error);
    void unload();
    void *lookup(const std::string &name) const;
    ski_aot_helpers *helpers() { return &helpers_; }
    const ski_aot_entry *find(std::uint64_t bytecode_ir_hash) const;
    const ski_aot_entry *find_code(const ski::ipc::CodeId &code_id) const;
    bool find_metadata(const ski::ipc::CodeId &code_id,
                       native_metadata_function &out) const;
    /* Resolve a provider-manifest type descriptor by stable type_id. */
    bool find_type(const ski::ipc::CodeId &type_id,
                   ski::ipc::TypeDesc &out) const;
    const ski::ipc::ProviderId &provider_id() const { return provider_id_; }
    const std::string &manifest() const { return manifest_; }

    /* Multi-provider bundle support: a provider may host an ordered set of
     * components loaded from separate artifacts. */
    void add_borrowed_component(native_provider *provider,
                                const ski::ipc::ProviderId &id);
    void add_owned_component(std::unique_ptr<native_provider> provider,
                             const ski::ipc::ProviderId &id);
    std::size_t provider_count() const;
    const ski::ipc::ProviderId &component_provider_id(
        std::size_t index) const;
    const ski_aot_entry *find_code_at(std::size_t index,
                                      const ski::ipc::CodeId &code_id) const;
    bool find_metadata_at(std::size_t index,
                          const ski::ipc::CodeId &code_id,
                          native_metadata_function &out) const;
    bool find_type_at(std::size_t index, const ski::ipc::CodeId &type_id,
                      ski::ipc::TypeDesc &out) const;

  private:
    bool load_manifest_metadata(std::string &error);
    bool load_manifest_bytes(std::string_view bytes, std::string &error);
    void clear_manifest_metadata();
    void *handle_ = nullptr;
    ski_aot_helpers helpers_{};
    const ski_aot_entry_table *entries_ = nullptr;
    ski::ipc::ProviderId provider_id_{};
    std::string manifest_;
    struct bundle_component {
        native_provider *provider = nullptr;
        std::unique_ptr<native_provider> owned;
        ski::ipc::ProviderId id;
    };
    std::vector<bundle_component> components_;
    std::unordered_map<std::string, std::shared_ptr<ski::bc::BytecodeIr>>
        metadata_protos_;
    std::unordered_map<std::string, native_metadata_function> metadata_functions_;
    std::unordered_map<std::string, ski::ipc::TypeDesc> types_;
    std::string temporary_root_;
#if defined(__linux__) || defined(__APPLE__)
    void *object_mapping_ = nullptr;
    std::size_t object_mapping_size_ = 0;
#endif
    std::unordered_map<std::string, void *> object_symbols_;
};

} // namespace aot
} // namespace ski

#endif
