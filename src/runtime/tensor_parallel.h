#ifndef SKI_TENSOR_PARALLEL_H
#define SKI_TENSOR_PARALLEL_H

#include <cstddef>
#include <functional>

namespace ski {
namespace tensor_parallel {

/* Optional CPU parallelism for tensor kernels.
 *
 * The kernels stay exactly the same; work is only split when every output
 * element is owned by exactly one worker, so results are identical to the
 * single-threaded path (no reassociated reductions).  Parallelism is
 * disabled in builds without the thread capability. */

/* Effective worker count (>= 1).  Defaults to the physical core count and
 * can be overridden with SKI_TENSOR_THREADS or set_threads(). */
int threads();
/* Override the worker count; 0 restores the default.  Values are clamped to
 * [1, physical cores]. */
void set_threads(int threads);
/* Physical cores, or logical processors when the count is unknown. */
int physical_cores();

/* Run fn(block) for every block in [0, blocks) on the pool.  Nested calls
 * run inline on the calling thread. */
void parallel_for_blocks(std::size_t blocks,
                         const std::function<void(std::size_t)> &fn);

/* True when a matmul of this shape is large enough to pay for the split. */
bool matmul_worth_parallelizing(std::size_t m, std::size_t k, std::size_t n);

} // namespace tensor_parallel
} // namespace ski

#endif
