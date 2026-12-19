#ifndef SKI_HTTP1_SERVER_IO_H
#define SKI_HTTP1_SERVER_IO_H

#include "tls_server_options.h"
#include "valuetype.h"

#include <vector>

namespace ski {
namespace http_internal {

value_t *http_listen(const std::vector<value_t *> &args);
value_t *http_listen_tls(const std::vector<value_t *> &args);
value_t *http_accept(const std::vector<value_t *> &args);
value_t *http_accept_async(const std::vector<value_t *> &args);
value_t *http_respond(const std::vector<value_t *> &args);
value_t *http_respond_async(const std::vector<value_t *> &args);

bool parse_tls_certs(
    value_t *dict, const char *who,
    std::vector<ski_tls_server_options::sni_cert> &out);

/*
 * Send exactly `length` bytes of a file starting at `offset` to a plaintext
 * HTTP/1 stream.  Uses uv_fs_sendfile when the stream is a raw TCP socket and
 * falls back to chunked reads otherwise.  Returns false when the transfer
 * could not be completed.
 */
bool send_file_body(value_t *stream, const std::string &path,
                    std::size_t offset, std::size_t length,
                    long long timeout_ms);
#ifdef SKI_ENABLE_TLS
value_t *build_server_tls_options(value_t *server);
#else
/* Always declared: server call sites exist in non-TLS builds too.  The
 * stub reports an error when TLS options are actually requested. */
value_t *build_server_tls_options(value_t *server);
#endif
value_t *tls_certs_value(
    const std::vector<ski_tls_server_options::sni_cert> &certs);

} // namespace http_internal
} // namespace ski

#endif
