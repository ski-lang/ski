#ifndef SKI_IO_H
#define SKI_IO_H

#include "valuetype.h"

#include <cstdint>
#include <string>
#include <vector>

struct value_t *call_io_builtin(
    int functype, const std::vector<struct value_t *> &args);

/* Zero-timeout OS readiness helper shared by pipe / socket stream ops. */
bool stream_fd_ready(std::intptr_t fd, bool &readable, bool &writable,
                     bool &closed, std::string &error);

#endif
