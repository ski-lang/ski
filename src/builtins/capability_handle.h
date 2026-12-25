#ifndef SKI_CAPABILITY_HANDLE_H
#define SKI_CAPABILITY_HANDLE_H

#include "ipc_native_protocol.h"
#include "valuetype.h"

#include <cstdint>
#include <string>
#include <vector>

#ifdef _WIN32
/* Native capability handle: POSIX file descriptor or Windows HANDLE value
 * stored as an integer only inside the runtime; never placed on the wire. */
using capability_native_handle = std::intptr_t;
inline constexpr capability_native_handle kInvalidCapabilityHandle = 0;
using capability_channel_handle = void *;
inline constexpr capability_channel_handle kInvalidCapabilityChannel = nullptr;
#else
using capability_native_handle = int;
inline constexpr capability_native_handle kInvalidCapabilityHandle = -1;
using capability_channel_handle = int;
inline constexpr capability_channel_handle kInvalidCapabilityChannel = -1;
#endif

inline bool capability_channel_valid(capability_channel_handle channel) {
    return channel != kInvalidCapabilityChannel;
}

/* Create a receiver-side capability value owning `handle` (or invalid on
 * failure, in which case the caller must still release it). */
struct value_t *capability_import_value(ski::ipc::HandleKind kind,
                                        capability_native_handle handle,
                                        const std::string &name,
                                        std::string &error);

/* Export an OS-backed capability value (file, process pipe or a capability
 * received from another process) as a borrowed platform handle. */
bool capability_export_value(struct value_t *value,
                             ski::ipc::HandleKind &kind,
                             capability_native_handle &handle,
                             std::string &error);

/* Build the receiver Message.handles dict from an INVOKE handle table.
 * Ownership of every handle in `handles` is consumed on success; on failure
 * all handles are released. */
bool capability_build_handles(const std::vector<std::uint32_t> &kinds,
                              const std::vector<std::string> &names,
                              std::vector<capability_native_handle> &handles,
                              struct value_t *&handles_dict,
                              std::string &error);

void capability_close_handles(std::vector<capability_native_handle> &handles);

/* Send/receive a request-scoped batch of capability handles over the private
 * worker channel.  POSIX uses SCM_RIGHTS over a Unix socketpair; Windows
 * duplicates handles into `target_process` and sends the resulting handle
 * values over a named pipe. */
bool capability_send_handles(capability_channel_handle channel,
                             void *target_process,
                             std::uint32_t request_id,
                             const std::vector<capability_native_handle> &handles,
                             std::string &error);
bool capability_recv_handles(capability_channel_handle channel,
                             std::uint32_t request_id, std::size_t count,
                             std::vector<capability_native_handle> &handles,
                             std::string &error);

/* Open the inherited handle channel configured by an IPC parent. */
capability_channel_handle capability_open_channel(std::string &error);
void capability_close_channel(capability_channel_handle channel);

bool capability_is_value(const struct value_t *value);

#endif
