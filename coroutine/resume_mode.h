#ifndef BASE_COROUTINE_RESUME_MODE_H_
#define BASE_COROUTINE_RESUME_MODE_H_

namespace base {
// Fixed for the lifetime of an Executor. Both modes preserve FIFO order.
enum class CoroutineResumeMode : unsigned char {
  kCorralFifo,   // Always use corral's ready queue.
  kBaseChained,  // Use a single logical queue head when possible.
};
}  // namespace base
#endif  // BASE_COROUTINE_RESUME_MODE_H_
