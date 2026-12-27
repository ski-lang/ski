#include "typecheck_mode.h"

#include "typecheck.h"

#include <cstring>

namespace ski {
namespace typecheck {

namespace {

Mode g_mode = Mode::Warn;
SKI_THREAD_LOCAL bool g_suppressed = false;

} // namespace

void set_mode(Mode mode) {
    g_mode = mode;
}

suppress_scope::suppress_scope(bool enabled)
    : active_(enabled), previous_(g_suppressed) {
    if (active_)
        g_suppressed = true;
}

suppress_scope::~suppress_scope() {
    if (active_)
        g_suppressed = previous_;
}

Mode mode() {
    return g_mode;
}

bool suppressed() {
    return g_suppressed;
}

bool parse_mode(const char *text, Mode &mode) {
    if (!text)
        return false;
    if (std::strcmp(text, "off") == 0) {
        mode = Mode::Off;
        return true;
    }
    if (std::strcmp(text, "loose") == 0) {
        mode = Mode::Loose;
        return true;
    }
    if (std::strcmp(text, "warn") == 0) {
        mode = Mode::Warn;
        return true;
    }
    if (std::strcmp(text, "strict") == 0) {
        mode = Mode::Strict;
        return true;
    }
    return false;
}

const char *mode_name(Mode mode) {
    switch (mode) {
        case Mode::Off: return "off";
        case Mode::Loose: return "loose";
        case Mode::Warn: return "warn";
        case Mode::Strict: return "strict";
    }
    return "warn";
}

} // namespace typecheck
} // namespace ski
