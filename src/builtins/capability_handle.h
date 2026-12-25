#ifndef SKI_CAPABILITY_HANDLE_H
#define SKI_CAPABILITY_HANDLE_H

#include "ipc_native_protocol.h"
#include "valuetype.h"

#include <cstdint>
#include <string>
#include <vector>

/* Create a receiver-side capability value owning `fd` (or -1 on failure, in
 * which case the caller must close `fd`). */
struct value_t *capability_import_value(ski::ipc::HandleKind kind, int fd,
                                        const std::string &name,
                                        std::string &error);

/* Export an OS-backed capability value (file, process pipe or a capability
 * received from another process) as a borrowed descriptor. */
bool capability_export_value(struct value_t *value,
                             ski::ipc::HandleKind &kind, int &fd,
                             std::string &error);

/* Build the receiver Message.handles dict from an INVOKE handle table.
 * Ownership of every descriptor in `fds` is consumed on success; on failure
 * all descriptors are closed. */
bool capability_build_handles(const std::vector<std::uint32_t> &kinds,
                              const std::vector<std::string> &names,
                              std::vector<int> &fds,
                              struct value_t *&handles,
                              std::string &error);

void capability_close_fds(std::vector<int> &fds);

/* Send/receive a request-scoped batch of descriptors over a POSIX Unix
 * socket using SCM_RIGHTS.  Windows returns handle_unsupported. */
bool capability_send_fds(int socket_fd, std::uint32_t request_id,
                         const std::vector<int> &fds, std::string &error);
bool capability_recv_fds(int socket_fd, std::uint32_t request_id,
                         std::size_t count, std::vector<int> &fds,
                         std::string &error);

/* Open the inherited handle channel configured by an IPC parent.  Returns
 * -1 when no channel is configured or the platform does not support it. */
int capability_open_channel(std::string &error);
void capability_close_channel(int fd);

bool capability_is_value(const struct value_t *value);

#endif
