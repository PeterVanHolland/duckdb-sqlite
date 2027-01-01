//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/sqlite_check_writer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {
class ClientContext;
class Constraint;
struct CreateTableInfo;

//! Writes a CHECK constraint for SQLite with the meaning it has in DuckDB, or refuses it
string WriteSQLiteCheckConstraint(ClientContext &context, const CreateTableInfo &info, const Constraint &constraint);

} // namespace duckdb
