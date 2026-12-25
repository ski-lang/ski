#ifndef SKI_AOT_LOWER_H
#define SKI_AOT_LOWER_H

#include "bytecode.h"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace ski {
namespace aot {

/*
 * Collects several lowered Protos into one LLVM module together with the
 * `ski_aot_entry_table` registry consumed by native_provider.
 */
class native_module_builder {
  public:
    /* Lower one Proto and register it by fingerprint.  Returns the
     * fingerprint even when an identical Proto was already added. */
    bool add(const ski::bc::Proto &proto, std::uint64_t &hash,
             std::string &error);
    std::string text() const;
    std::size_t size() const { return entries_.size(); }

  private:
    struct entry {
        std::uint64_t hash = 0;
        std::string symbol;
        std::string name;
        std::string scalar_abi;
        std::array<std::uint8_t, 16> code_id{};
    };
    std::vector<entry> entries_;
    std::string functions_;
};

/*
 * Lower a single Proto to textual LLVM IR with the entry symbol
 * `native_entry`.  Supported opcodes: LoadParam, integer LoadConst,
 * Add/Sub/Mul/Div/Mod, Neg, CmpJump, Jump, LoadNull, Pop, PushScope,
 * PopScope and Return.
 */
bool lower_proto_to_llvm(const ski::bc::Proto &proto, std::string &ir,
                         std::string &error);

} // namespace aot
} // namespace ski

#endif
