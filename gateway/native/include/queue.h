// 有界队列：满了丢最旧的一条并计数，保证生产者（采集线程）永不阻塞
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <mutex>

template <typename T>
class BoundedQueue {
 public:
  explicit BoundedQueue(size_t capacity) : capacity_(capacity) {}

  // 入队；队列满时丢弃最旧的元素，dropped 置 true
  void push_drop_oldest(const T& value, bool* dropped = nullptr) {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) return;
    if (q_.size() >= capacity_) {
      q_.pop_front();
      ++dropped_total_;
      if (dropped) *dropped = true;
    }
    q_.push_back(value);
    cv_.notify_one();
  }

  // 出队；返回 false 表示队列已关闭且已空（或超时）
  bool pop(T* out, int timeout_ms) {
    std::unique_lock<std::mutex> lock(mu_);
    if (!cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                      [this] { return closed_ || !q_.empty(); })) {
      return false;
    }
    if (q_.empty()) return false;  // closed 且已空
    *out = q_.front();
    q_.pop_front();
    return true;
  }

  void close() {
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
    cv_.notify_all();
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(mu_);
    return q_.size();
  }

  uint64_t dropped_total() const {
    std::lock_guard<std::mutex> lock(mu_);
    return dropped_total_;
  }

 private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::deque<T> q_;
  size_t capacity_;
  bool closed_ = false;
  uint64_t dropped_total_ = 0;
};
