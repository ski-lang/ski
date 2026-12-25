#ifndef SKI_PROCESS_SPAWN_H
#define SKI_PROCESS_SPAWN_H

#include "valuetype.h"

#include <cstdint>
#include <vector>

struct value_t *call_process_spawn_builtin(
    int functype, const std::vector<struct value_t *> &args);

/* Poll a process without waiting or killing it. Returns true when it exited. */
bool process_try_wait(struct value_t *process, long long &status);

/* Return the native OS handle backing a process pipe stream value. */
bool process_pipe_native_handle(struct value_t *value, std::intptr_t &handle);

void process_spawn_shutdown();
void process_spawn_finish();

#endif
