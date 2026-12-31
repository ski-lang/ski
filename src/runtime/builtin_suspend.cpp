#include "builtin_suspend.h"

#include <cstring>
#include <unordered_set>

bool builtin_path_may_suspend(const std::string &path) {
    static const std::unordered_set<std::string> paths = {
        /* Waiting or handing control to the scheduler. */
        "std.task.wait", "std.task.yield", "std.task.join",
        "std.task.select",
        /* Channels and thread hand-off block until the peer is ready. */
        "std.channel.recv", "std.channel.send", "std.channel.select",
        "std.thread.channel_recv", "std.thread.channel_send",
        /* Blocking I/O entry points. */
        "std.net.tcp_accept", "std.net.tcp_connect", "std.net.tcp_recv",
        "std.net.tcp_send", "std.net.udp_recvfrom", "std.net.udp_sendto",
        "std.io.read_line", "std.io.read_all", "std.io.read_exact",
        "std.io.select",
        "std.fs.watch_next",
    };
    return paths.count(path) != 0;
}

bool builtin_name_may_suspend(const char *name) {
    if (!name || !*name)
        return false;
    static const std::unordered_set<std::string> names = {
        "wait", "recv", "send", "accept", "connect", "sleep", "yield",
        "join", "park", "unpark",
    };
    return names.count(name) != 0;
}
