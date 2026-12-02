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

#ifndef THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_FUNCTION_CATALOG_H_
#define THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_FUNCTION_CATALOG_H_

#include <memory>
#include <string>

#include "google/protobuf/struct.pb.h"
#include "googlesql/public/function.h"
#include "googlesql/public/table_valued_function.h"
#include "googlesql/public/type.h"
#include "googlesql/public/types/type_factory.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "backend/common/case.h"
#include "backend/query/column_expression_analysis_cache.h"
#include "backend/schema/catalog/schema.h"

namespace google {
namespace spanner {
namespace emulator {
namespace backend {

constexpr char kCloudSpannerEmulatorFunctionCatalogName[] = "Spanner";

std::unique_ptr<googlesql::Function> CreateSecureContextFunction(
    absl::string_view catalog_name,
    const absl::flat_hash_map<std::string, google::protobuf::Value>&
        secure_context);

// A catalog of all SQL functions.
//
// The FunctionCatalog supports looking up a function by name and enumerating
// all existing functions.
class FunctionCatalog {
 public:
  // catalog_name allows tests to override the catalog name.
  // Overriding the catalog name is required for some PG dialect testing.
  // Constructs a function catalog. When `catalog_name` is
  // `kCloudSpannerEmulatorFunctionCatalogName` (the default), immutable
  // built-in, ML, PG, and search functions (along with their parameter types)
  // are shared from a process-wide base catalog rather than built with
  // `type_factory`; only schema-dependent functions are created per instance.
  explicit FunctionCatalog(googlesql::TypeFactory* type_factory,
                           const std::string& catalog_name =
                               kCloudSpannerEmulatorFunctionCatalogName,
                           const backend::Schema* schema = nullptr,
                           bool enable_analysis_cache = true);
  void GetFunction(const std::string& name,
                   const googlesql::Function** output) const;
  void GetFunctions(
      absl::flat_hash_set<const googlesql::Function*>* output) const;
  void GetTableValuedFunction(
      const std::string& name,
      const googlesql::TableValuedFunction** output) const;

  void SetLatestSchema(const backend::Schema* schema);

  const backend::Schema* GetLatestSchema() const { return latest_schema_; }

  // Analyses of column expressions that reference this catalog's functions.
  ColumnExpressionAnalysisCache* column_expression_analyses() const {
    return enable_analysis_cache_ ? &column_expression_analyses_ : nullptr;
  }

 private:
  struct SharedBuiltInCatalog;

  FunctionCatalog(googlesql::TypeFactory* type_factory,
                  const std::string& catalog_name,
                  const backend::Schema* schema, bool enable_analysis_cache,
                  database_api::DatabaseDialect dialect);

  static const SharedBuiltInCatalog* GetSharedBuiltInCatalog(
      database_api::DatabaseDialect dialect);

  void AddGoogleSQLBuiltInFunctions(googlesql::TypeFactory* type_factory);
  void AddPGLambdaFunctions();
  void AddStaticSpannerFunctions();
  void AddSchemaDependentSpannerFunctions();
  void AddGraphSafeToJsonSignatures();

  bool enable_analysis_cache_ = true;
  mutable ColumnExpressionAnalysisCache column_expression_analyses_;
  void AddMlFunctions(googlesql::TypeFactory* type_factory);
  void AddSearchFunctions(googlesql::TypeFactory* type_factory,
                          database_api::DatabaseDialect dialect);

  void AddSpannerPGFunctions();
  void AddFunctionAliases();

  std::unique_ptr<googlesql::Function> GetPGToCharFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetPGExtractFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetPGCastToTimestampFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetPGCastToStringFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetPGDateTruncFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetInternalSequenceStateFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetTableColumnIdentityStateFunction(
      const std::string& catalog_name);

  std::unique_ptr<googlesql::Function> GetNextSequenceValueFunction(
      const std::string& catalog_name);

  // Immutable process-wide built-in functions shared across all databases using
  // the default catalog name. Null when a custom catalog_name is used or while
  // constructing the shared base via the private dialect constructor.
  const SharedBuiltInCatalog* shared_base_ = nullptr;
  CaseInsensitiveStringMap<std::unique_ptr<googlesql::Function>> functions_;
  CaseInsensitiveStringMap<std::unique_ptr<googlesql::TableValuedFunction>>
      table_valued_functions_;
  const std::string catalog_name_;
  // A pointer to the latest schema, since some functions need to access it
  // (e.g. sequence functions).
  const backend::Schema* latest_schema_;
};

// Lightweight FunctionCatalog wrapper used during DDL validation and backfills.
// Built-in functions are served from the process-wide shared base catalog, so
// each instance only allocates the few schema-dependent functions.
class PooledFunctionCatalog {
 public:
  explicit PooledFunctionCatalog(const backend::Schema* latest_schema);
  ~PooledFunctionCatalog() = default;
  PooledFunctionCatalog(const PooledFunctionCatalog&) = delete;
  PooledFunctionCatalog& operator=(const PooledFunctionCatalog&) = delete;

  FunctionCatalog* get() { return &catalog_; }

 private:
  FunctionCatalog catalog_;
};

}  // namespace backend
}  // namespace emulator
}  // namespace spanner
}  // namespace google

#endif  // THIRD_PARTY_CLOUD_SPANNER_EMULATOR_BACKEND_QUERY_FUNCTION_CATALOG_H_
