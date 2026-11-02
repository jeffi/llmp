#pragma once
#include <array>
#include <cstddef>
#include <iterator>  // std::forward_iterator_tag (M1: was missing, compiled transitively)

namespace llmp::util {

// Templated header-only (util.md §1): push_back overwrites oldest, iterate
// oldest→newest; used for RequestRecord buffers. No allocs.
template <class T, size_t N>
class FixedRing {
 public:
  static_assert(N > 0, "FixedRing needs capacity");

  void push_back(const T& v) {
    buf_[write_] = v;
    write_ = (write_ + 1) % N;
    if (count_ < N) ++count_;
  }

  size_t size() const { return count_; }
  bool   empty() const { return count_ == 0; }
  bool   full() const { return count_ == N; }

  class Iterator {
   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type        = T;
    using difference_type   = std::ptrdiff_t;
    using reference         = const T&;
    using pointer           = const T*;

    Iterator(const FixedRing* ring, size_t i) : ring_(ring), i_(i) {}
    const T& operator*() const { return ring_->buf_[(ring_->oldest() + i_) % N]; }
    const T* operator->() const { return &**this; }
    Iterator& operator++() { ++i_; return *this; }
    Iterator operator++(int) { Iterator t = *this; ++(*this); return t; }
    bool operator==(const Iterator&) const = default;

   private:
    const FixedRing* ring_;
    size_t i_;
  };

  Iterator begin() const { return Iterator(this, 0); }
  Iterator end() const { return Iterator(this, count_); }

 private:
  size_t oldest() const { return (write_ + N - count_) % N; }

  std::array<T, N> buf_{};
  size_t write_ = 0;
  size_t count_ = 0;
};

}  // namespace llmp::util
