#ifndef SKI_AOT_LOWER_H
#define SKI_AOT_LOWER_H

#include "bytecode.h"
#include "ipc_native_protocol.h"

#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ski {
namespace aot {

/*
 * Collects several lowered Protos into one LLVM module together with the
 * `ski_aot_entry_table` registry consumed by native_provider.
 */
class native_module_builder {
  public:
    /* Lower one BytecodeIr and register it by fingerprint.  Returns the
     * fingerprint even when an identical BytecodeIr was already added. */
    bool add(const ski::bc::BytecodeIr &proto, std::uint64_t &hash,
             std::string &error);
    /* Lower a function_code-owned BytecodeIr with its closure/default/pattern
     * layout included in the normalized semantic code identity. */
    bool add_function(const function_code &code,
                      const ski::bc::BytecodeIr &proto, std::uint64_t &hash,
                      std::string &error);
    std::string text();
    std::size_t size() const { return entries_.size(); }

  private:
    struct entry {
        std::uint64_t hash = 0;
        std::string symbol;
        std::string name;
        std::string scalar_abi;
        std::array<std::uint8_t, 16> code_id{};
    };
    struct function_meta {
        std::vector<std::uint32_t> upvalue_slots;
        std::vector<std::uint8_t> default_present;
        std::vector<std::array<std::uint8_t, 16>> default_ids;
        bool has_pattern = false;
        std::array<std::uint8_t, 16> pattern_id{};
        std::vector<std::uint32_t> pattern_roots;
        std::vector<std::uint8_t> upvalue_used;
        std::vector<std::string> global_names;
    };
    struct function_identity {
        ski::ipc::ProtoLayout layout;
        ski::ipc::CodeId code_id;
        bool has_code_id = false;
        std::uint64_t generation = 0;
    };
    bool add_impl(const ski::bc::BytecodeIr &proto,
                  const ski::ipc::ProtoLayout *layout,
                  const ski::ipc::CodeId *identity_override,
                  std::uint64_t &hash, std::string &error);
    const function_identity &ensure_function_identity(
        const function_code &code, const ski::bc::BytecodeIr *body);
    void collect_metadata(const ski::bc::BytecodeIr &proto,
                          const ski::ipc::CodeId *identity = nullptr);
    void note_function_code(const std::shared_ptr<function_code> &code);
    std::vector<entry> entries_;
    std::string functions_;
    std::map<std::string, std::shared_ptr<ski::bc::BytecodeIr>> metadata_protos_;
    std::map<std::string, function_meta> function_meta_;
    std::unordered_set<std::string> scanned_metadata_;
    std::unordered_map<const function_code *, function_identity>
        function_identities_;
};

/*
 * Lower a single BytecodeIr to textual LLVM IR with the entry symbol
 * `native_entry`.  Supported opcodes: LoadParam, integer LoadConst,
 * Add/Sub/Mul/Div/Mod, Neg, CmpJump, Jump, LoadNull, Pop, PushScope,
 * PopScope and Return.
 */
bool lower_bytecode_ir_to_llvm(const ski::bc::BytecodeIr &proto, std::string &ir,
                         std::string &error);

} // namespace aot
} // namespace ski

#endif
