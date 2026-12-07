#include <chrono>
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
  active->ReleaseCapacity();
  active->ReleaseCapacity();
  active.reset();
  Check(queue.TryPush(third, 4) && !third);
  queue.Close();
  auto next = queue.Take();
  Check(next && *next->value == 2);
  next.reset();
  auto last = queue.Take();
  Check(last && *last->value == 3);
  last.reset();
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
  in_flight.reset();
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

  Queue exception_path(1, 1);
  auto original = std::make_unique<int>(7);
  Check(exception_path.TryPush(original, 1));
  try {
    auto entry = exception_path.Take();
    Check(entry && *entry->value == 7);
    auto moved = std::move(*entry);
    throw 7;
  } catch (int) {
    // Moving and unwinding release one reservation.
  }
  Check(exception_path.TryPush(original = std::make_unique<int>(8), 1));
  exception_path.Cancel();

  Queue timed(1, 1);
  Check(!timed.TakeFor(std::chrono::milliseconds{1}));
  auto pending = std::make_unique<int>(9);
  Check(timed.TryPush(pending, 1));
  auto timed_item = timed.TakeFor(std::chrono::milliseconds{1});
  Check(timed_item && *timed_item->value == 9);
  timed_item.reset();
  timed.Cancel();
  Check(!timed.TakeFor(std::chrono::milliseconds{10}));

  Queue waiting(1, 1);
  auto result =
      std::async(std::launch::async, [&waiting] { return waiting.Take(); });
  waiting.Close();
  Check(!result.get());
}
