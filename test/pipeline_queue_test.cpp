#include <future>
#include <memory>
#include <stdexcept>
#include <thread>

#include "bounded_queue.h"

namespace {
void Check(bool condition) {
  if (!condition) throw std::runtime_error("queue invariant failed");
}
}  // namespace

int main() {
  using Queue =
      EMBEDDEDIPC::PIPELINE::INTERNAL::BoundedQueue<std::unique_ptr<int>>;
  Queue queue(2, 6);
  auto first = std::make_unique<int>(1);
  auto second = std::make_unique<int>(2);
  auto third = std::make_unique<int>(3);
  Check(queue.TryPush(first, 4) && !first);
  auto active = queue.Take();
  Check(active && *active->value == 1);
  Check(!queue.TryPush(second, 3) && second);
  Check(queue.TryPush(second, 2) && !second);
  Check(!queue.TryPush(third, 0) && third);
  queue.Complete(active->bytes);
  active.reset();
  Check(queue.TryPush(third, 4) && !third);
  queue.Close();
  auto next = queue.Take();
  Check(next && *next->value == 2);
  queue.Complete(next->bytes);
  next = queue.Take();
  Check(next && *next->value == 3);
  queue.Complete(next->bytes);
  Check(!queue.Take());
  const auto peaks = queue.HighWatermark();
  Check(peaks.items == 2 && peaks.bytes == 6);

  Queue cancelled(2, 8);
  auto owned = std::make_unique<int>(4);
  Check(cancelled.TryPush(owned, 4));
  auto in_flight = cancelled.Take();
  owned = std::make_unique<int>(5);
  Check(cancelled.TryPush(owned, 4));
  cancelled.Cancel();
  cancelled.Complete(in_flight->bytes);
  Check(!cancelled.Take());
  owned = std::make_unique<int>(6);
  Check(!cancelled.TryPush(owned, 1) && owned);

  // Exercise publication and capacity accounting while ownership is moving
  // between a producer and a consumer.
  Queue concurrent(4, 16);
  auto consumer = std::async(std::launch::async, [&concurrent] {
    int expected = 0;
    while (auto entry = concurrent.Take()) {
      Check(*entry->value == expected++);
      concurrent.Complete(entry->bytes);
    }
    return expected;
  });
  for (int i = 0; i < 10000; ++i) {
    auto item = std::make_unique<int>(i);
    while (!concurrent.TryPush(item, 4)) std::this_thread::yield();
  }
  concurrent.Close();
  Check(consumer.get() == 10000);
  const auto concurrent_peaks = concurrent.HighWatermark();
  Check(concurrent_peaks.items <= 4 && concurrent_peaks.bytes <= 16);

  Queue waiting(1, 1);
  auto result =
      std::async(std::launch::async, [&waiting] { return waiting.Take(); });
  waiting.Close();
  Check(!result.get());
}
