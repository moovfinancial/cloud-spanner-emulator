//
// Copyright 2020 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//

#include "backend/locking/manager.h"

#include <atomic>
#include <map>
#include <memory>
#include <thread>  // NOLINT
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "googlesql/base/testing/status_matchers.h"
#include "tests/common/proto_matchers.h"
#include "absl/time/clock.h"
#include "backend/common/ids.h"
#include "common/config.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

namespace {

class LockManagerTest : public testing::Test {
 public:
  LockManagerTest()
      : request_(LockMode::kExclusive, "table", KeyRange::All(), {}) {}

  Clock* clock() { return &clock_; }
  LockManager* manager() { return &manager_; }
  const LockRequest& request() { return request_; }

 private:
  Clock clock_;
  LockManager manager_ = LockManager(&clock_);
  LockRequest request_;
};

TEST_F(LockManagerTest, SingleTransactionAcquiresLock) {
  std::unique_ptr<LockHandle> lh =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  lh->EnqueueLock(request());
  EXPECT_FALSE(lh->IsBlocked());
  GOOGLESQL_EXPECT_OK(lh->Wait());
}

TEST_F(LockManagerTest, ConcurrentTransactionIsAborted) {
  std::unique_ptr<LockHandle> lh1 =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  std::unique_ptr<LockHandle> lh2 =
      manager()->CreateHandle(TransactionID(2),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));

  // First transaction gets the lock.
  lh1->EnqueueLock(request());
  EXPECT_FALSE(lh1->IsBlocked());
  GOOGLESQL_EXPECT_OK(lh1->Wait());
  EXPECT_FALSE(lh1->IsBlocked());
  EXPECT_FALSE(lh1->IsAborted());

  // Second transaction does not get the lock.
  lh2->EnqueueLock(request());
  EXPECT_FALSE(lh2->IsBlocked());
  EXPECT_TRUE(lh2->IsAborted());
  EXPECT_THAT(lh2->Wait(),
              googlesql_base::testing::StatusIs(absl::StatusCode::kAborted));
  EXPECT_TRUE(lh2->IsAborted());
}

TEST_F(LockManagerTest, WaitingTransactionAcquiresLockAfterRelease) {
  config::set_lock_wait_timeout(absl::Seconds(10));
  std::unique_ptr<LockHandle> lh1 =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  std::unique_ptr<LockHandle> lh2 =
      manager()->CreateHandle(TransactionID(2),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  lh1->EnqueueLock(request());
  GOOGLESQL_EXPECT_OK(lh1->Wait());

  std::thread release([&] {
    absl::SleepFor(absl::Milliseconds(50));
    lh1->UnlockAll();
  });
  lh2->EnqueueLock(request());
  release.join();

  GOOGLESQL_EXPECT_OK(lh2->Wait());
  EXPECT_FALSE(lh2->IsAborted());
  config::set_lock_wait_timeout(absl::ZeroDuration());
}

TEST_F(LockManagerTest, WaitingTransactionIsAbortedAfterTimeout) {
  config::set_lock_wait_timeout(absl::Milliseconds(20));
  std::unique_ptr<LockHandle> lh1 =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  std::unique_ptr<LockHandle> lh2 =
      manager()->CreateHandle(TransactionID(2),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  lh1->EnqueueLock(request());
  GOOGLESQL_EXPECT_OK(lh1->Wait());

  lh2->EnqueueLock(request());
  EXPECT_THAT(lh2->Wait(),
              googlesql_base::testing::StatusIs(absl::StatusCode::kAborted));
  config::set_lock_wait_timeout(absl::ZeroDuration());
}

TEST_F(LockManagerTest, SequentialTransactionAcquiresLock) {
  std::unique_ptr<LockHandle> lh1 =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  std::unique_ptr<LockHandle> lh2 =
      manager()->CreateHandle(TransactionID(2),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  std::unique_ptr<LockHandle> lh3 =
      manager()->CreateHandle(TransactionID(3),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));

  // First transaction gets the lock.
  lh1->EnqueueLock(request());
  GOOGLESQL_EXPECT_OK(lh1->Wait());

  // Second transaction does not get the lock yet.
  lh2->EnqueueLock(request());
  EXPECT_THAT(lh2->Wait(),
              googlesql_base::testing::StatusIs(absl::StatusCode::kAborted));

  // First transaction unlocks.
  lh1->UnlockAll();

  // Second transaction is still in a final aborted state.
  EXPECT_THAT(lh2->Wait(),
              googlesql_base::testing::StatusIs(absl::StatusCode::kAborted));

  // Now another transaction can get the lock.
  lh3->EnqueueLock(request());
  GOOGLESQL_EXPECT_OK(lh3->Wait());
}

TEST_F(LockManagerTest, TransactionsThatDidNotAcquireLockCanReleaseIt) {
  std::unique_ptr<LockHandle> lh1 =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  lh1->UnlockAll();

  std::unique_ptr<LockHandle> lh2 =
      manager()->CreateHandle(TransactionID(1),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  lh2->EnqueueLock(request());
  EXPECT_FALSE(lh2->IsBlocked());
  GOOGLESQL_EXPECT_OK(lh2->Wait());
}

TEST_F(LockManagerTest, EnsuresSerializationWithParallelTransactions) {
  // Simulate a thread-safe mvcc store with a single key. Even though multiple
  // threads access this store, they are synchronized by the lock manager.
  // Concurrent access issues are expected to be caught by tsan.
  std::map<absl::Time, int> value{{absl::InfinitePast(), 0}};
  auto SetValue = [&value](absl::Time t, int i) { value[t] = i; };
  auto GetValue = [&value](absl::Time t) {
    auto itr = value.upper_bound(t);
    --itr;
    return itr->second;
  };

  // Start n threads each doing a transactional increment k times.
  int n = 20;
  int k = 10;
  std::vector<std::thread> threads;
  std::atomic<int> id_counter(0);
  for (int i = 0; i < n; ++i) {
    threads.emplace_back(
        [&](int i) {
          for (int j = 0; j < k; ++j) {
            while (true) {
              // Get a lock.
              std::unique_ptr<LockHandle> lh = manager()->CreateHandle(
                  TransactionID(++id_counter),
                  /*try_abort_fn=*/nullptr, TransactionPriority(1));
              lh->EnqueueLock(request());
              absl::Status status = lh->Wait();

              // Retry on aborts.
              if (status.code() == absl::StatusCode::kAborted) {
                continue;
              } else {
                GOOGLESQL_ASSERT_OK(status);
              }

              // We got the lock, increment the counter.
              int cur_value = GetValue(absl::InfiniteFuture());
              int new_value = cur_value + 1;
              SetValue(clock()->Now(), new_value);

              // Unlock the lock.
              lh->UnlockAll();
              break;
            }
          }
        },
        i);
  }

  // Wait for all threads to complete.
  for (std::thread& thread : threads) {
    thread.join();
  }

  // Expect that the counter was incremented n*k times.
  EXPECT_EQ(n * k, GetValue(absl::InfiniteFuture()));
}

TEST_F(LockManagerTest, DestroyingActiveLockHandleReleasesLock) {
  struct ScopedAbortProb {
    int prev = config::abort_current_transaction_probability();
    explicit ScopedAbortProb(int p) {
      config::set_abort_current_transaction_probability(p);
    }
    ~ScopedAbortProb() {
      config::set_abort_current_transaction_probability(prev);
    }
  } scoped_prob(100);

  int abort_calls = 0;
  {
    std::unique_ptr<LockHandle> lh1 = manager()->CreateHandle(
        TransactionID(1),
        [&]() -> absl::Status {
          ++abort_calls;
          return absl::OkStatus();
        },
        TransactionPriority(1));
    lh1->EnqueueLock(request());
    GOOGLESQL_ASSERT_OK(lh1->Wait());
    // Destroy lh1 without calling UnlockAll().
  }

  std::unique_ptr<LockHandle> lh2 =
      manager()->CreateHandle(TransactionID(2),
                              /*try_abort_fn=*/nullptr, TransactionPriority(1));
  lh2->EnqueueLock(request());
  GOOGLESQL_EXPECT_OK(lh2->Wait());
  EXPECT_EQ(abort_calls, 0);
}

TEST_F(LockManagerTest, ConcurrentDestroyAndEnqueueLockDoesNotUseAfterFree) {
  struct ScopedAbortProb {
    int prev = config::abort_current_transaction_probability();
    explicit ScopedAbortProb(int p) {
      config::set_abort_current_transaction_probability(p);
    }
    ~ScopedAbortProb() {
      config::set_abort_current_transaction_probability(prev);
    }
  } scoped_prob(100);

  constexpr int kThreads = 8;
  constexpr int kIters = 200;
  std::atomic<int> id_counter(0);
  std::atomic<int> aborted_after_destroy(0);
  std::vector<std::thread> threads;
  for (int i = 0; i < kThreads; ++i) {
    threads.emplace_back([&]() {
      for (int j = 0; j < kIters; ++j) {
        auto alive = std::make_shared<std::atomic<bool>>(true);
        auto lh = manager()->CreateHandle(
            TransactionID(++id_counter),
            [alive, &aborted_after_destroy]() -> absl::Status {
              if (!alive->load()) {
                ++aborted_after_destroy;
              }
              return absl::OkStatus();
            },
            TransactionPriority(1));
        lh->EnqueueLock(request());
        // Intentionally destroy lh without calling UnlockAll() while other
        // threads race to EnqueueLock and TryAbortTransaction.
        lh.reset();
        alive->store(false);
      }
    });
  }
  for (auto& t : threads) {
    t.join();
  }

  EXPECT_EQ(aborted_after_destroy.load(), 0);

  // Verify the lock manager is left with no stale active handle.
  std::unique_ptr<LockHandle> final_lh = manager()->CreateHandle(
      TransactionID(++id_counter), /*try_abort_fn=*/nullptr,
      TransactionPriority(1));
  final_lh->EnqueueLock(request());
  GOOGLESQL_EXPECT_OK(final_lh->Wait());
}

}  // namespace

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
