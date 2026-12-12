#ifndef BASE_NETWORK_SOCKET_QUEUE_H_
#define BASE_NETWORK_SOCKET_QUEUE_H_

#include <array>
#include <memory>
#include <utility>

#include "base/check.h"

namespace base {
namespace internal {

// Owner-thread intrusive queue. Operation supplies a `next` pointer; accepted
// operations keep stable addresses for cancellation and native I/O. No queue
// node allocation, shared ownership, locks or virtual dispatch are introduced.
template <class Operation>
class SocketOperationQueue {
 public:
  SocketOperationQueue() = default;
  SocketOperationQueue(const SocketOperationQueue&) = delete;
  SocketOperationQueue& operator=(const SocketOperationQueue&) = delete;

  ~SocketOperationQueue() { BASE_CHECK(!head_); }

  explicit operator bool() const noexcept { return head_ != nullptr; }

  Operation* front() const noexcept { return head_; }

  Operation* back() const noexcept { return tail_; }

  // Transfers ownership, preserving the address returned to an awaiter token.
  void Push(std::unique_ptr<Operation> operation) noexcept {
    operation->next = nullptr;
    if (tail_) {
      tail_->next = operation.get();
    } else {
      head_ = operation.get();
    }
    tail_ = operation.release();
  }

  // Requires a nonempty queue. Caller completes the node or transfers it to
  // another queue; it must not destroy a node still referenced by native I/O.
  std::unique_ptr<Operation> Pop() noexcept {
    auto* result = head_;
    head_ = result->next;
    if (!head_) {
      tail_ = nullptr;
    }
    result->next = nullptr;
    return std::unique_ptr<Operation>(result);
  }

  // Cold cancellation path. Never remove an operation still owned by native
  // I/O.
  std::unique_ptr<Operation> Remove(Operation* operation) noexcept {
    Operation* previous = nullptr;
    for (auto* current = head_; current; current = current->next) {
      if (current == operation) {
        if (previous) {
          previous->next = current->next;
        } else {
          head_ = current->next;
        }
        if (tail_ == current) {
          tail_ = previous;
        }
        current->next = nullptr;
        return std::unique_ptr<Operation>(current);
      }
      previous = current;
    }
    return {};
  }

 private:
  Operation* head_ = nullptr;
  Operation* tail_ = nullptr;
};

// Bounded reuse of retired operations. The transport moves the completion out
// and resets its node before recycling; this class owns no live payload view.
template <class Operation, size_t Capacity = 16>
class SocketOperationCache {
 public:
  // Reuse one already reset node; allocate only when the cache is empty.
  std::unique_ptr<Operation> Acquire() {
    return count_ ? std::move(nodes_[--count_]) : std::make_unique<Operation>();
  }

  // Whether another retired node would exceed the fixed retention bound.
  bool full() const noexcept { return count_ == Capacity; }

  // Keep a reset node for reuse, or destroy it when the cache is already full.
  void Recycle(std::unique_ptr<Operation> operation) noexcept {
    if (!full()) {
      nodes_[count_++] = std::move(operation);
    }
  }

 private:
  std::array<std::unique_ptr<Operation>, Capacity> nodes_;
  size_t count_ = 0;
};

}  // namespace internal
}  // namespace base

#endif  // BASE_NETWORK_SOCKET_QUEUE_H_
