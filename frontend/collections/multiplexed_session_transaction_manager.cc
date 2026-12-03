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

#include "frontend/collections/multiplexed_session_transaction_manager.h"

#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "backend/common/ids.h"
#include "common/errors.h"
#include "frontend/entities/transaction.h"

namespace google {
namespace spanner {
namespace emulator {
namespace frontend {

static constexpr absl::Duration kOldTransactionStalenessDuration =
    absl::Minutes(5);
static constexpr absl::Duration kTransactionStalenessDuration =
    absl::Minutes(2);

MultiplexedSessionTransactionManager::MultiplexedSessionTransactionManager()
    : last_clear_time_(absl::Now()),
      old_transaction_staleness_duration_(kOldTransactionStalenessDuration),
      staleness_check_duration_(kTransactionStalenessDuration) {}

MultiplexedSessionTransactionManager::MultiplexedSessionTransactionManager(
    absl::Duration old_transaction_staleness_duration,
    absl::Duration staleness_check_duration)
    : last_clear_time_(absl::Now()),
      old_transaction_staleness_duration_(old_transaction_staleness_duration),
      staleness_check_duration_(staleness_check_duration) {}

absl::Status MultiplexedSessionTransactionManager::AddToCurrentTransactions(
    std::shared_ptr<Transaction> txn, const std::string& database_uri,
    backend::TransactionID txn_id) {
  absl::MutexLock lock(mu_);
  current_transactions_.emplace(std::make_pair(database_uri, txn_id), txn);
  return absl::OkStatus();
}

absl::StatusOr<std::shared_ptr<Transaction>>
MultiplexedSessionTransactionManager::GetCurrentTransactionOnMultiplexedSession(
    const std::string& database_uri, backend::TransactionID txn_id) {
  absl::ReaderMutexLock lock(mu_);
  auto it = current_transactions_.find(std::make_pair(database_uri, txn_id));
  if (it != current_transactions_.end()) {
    // Transaction exists
    return it->second;
  }
  return error::TransactionNotFound(txn_id);
}

void MultiplexedSessionTransactionManager::DeleteTransactionsOfDatabase(
    const std::string& database_uri) {
  // Destroy the transactions after releasing `mu_` so their destructors do not
  // run while holding the manager lock.
  std::vector<std::shared_ptr<Transaction>> deleted;
  {
    absl::MutexLock lock(mu_);
    auto it = current_transactions_.lower_bound(std::make_pair(
        database_uri, std::numeric_limits<backend::TransactionID>::min()));
    while (it != current_transactions_.end() &&
           it->first.first == database_uri) {
      deleted.push_back(std::move(it->second));
      it = current_transactions_.erase(it);
    }
  }
}

std::vector<std::shared_ptr<Transaction>>
MultiplexedSessionTransactionManager::ClearOldTransactionsLocked() {
  std::vector<std::shared_ptr<Transaction>> deleted;
  absl::Time now = absl::Now();
  for (auto it = current_transactions_.begin();
       it != current_transactions_.end();) {
    if (it->second->IsClosed() ||
        (now - it->second->GetCreateTime() >
         old_transaction_staleness_duration_)) {
      deleted.push_back(std::move(it->second));
      it = current_transactions_.erase(it);
    } else {
      ++it;
    }
  }
  return deleted;
}

void MultiplexedSessionTransactionManager::ClearOldTransactions() {
  // Destroy evicted transactions after releasing `mu_` so their destructors
  // (which release locks and may drop the last Database ref) do not run under
  // the manager lock.
  std::vector<std::shared_ptr<Transaction>> deleted;
  {
    absl::MutexLock lock(mu_);
    deleted = ClearOldTransactionsLocked();
  }
}

void MultiplexedSessionTransactionManager::MaybeClearOldTransactions() {
  // Destroy evicted transactions after releasing `mu_`.
  std::vector<std::shared_ptr<Transaction>> deleted;
  {
    absl::MutexLock lock(mu_);
    if (absl::Now() - last_clear_time_ > staleness_check_duration_) {
      deleted = ClearOldTransactionsLocked();
      last_clear_time_ = absl::Now();
    }
  }
}

}  // namespace frontend
}  // namespace emulator
}  // namespace spanner
}  // namespace google
