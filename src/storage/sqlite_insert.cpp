#include "storage/sqlite_insert.hpp"
#include "storage/sqlite_catalog.hpp"
#include "storage/sqlite_transaction.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "sqlite_db.hpp"
#include "sqlite_scanner.hpp"
#include "sqlite_stmt.hpp"

namespace duckdb {

SQLiteInsert::SQLiteInsert(PhysicalPlan &physical_plan, LogicalOperator &op, TableCatalogEntry &table)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, op.types, 1), table(&table), schema(nullptr) {
}

SQLiteInsert::SQLiteInsert(PhysicalPlan &physical_plan, LogicalOperator &op, SchemaCatalogEntry &schema,
                           unique_ptr<BoundCreateTableInfo> info)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, op.types, 1), table(nullptr), schema(&schema),
      info(std::move(info)) {
}

//===--------------------------------------------------------------------===//
// States
//===--------------------------------------------------------------------===//
class SQLiteInsertGlobalState : public GlobalSinkState {
public:
	explicit SQLiteInsertGlobalState(ClientContext &context) : insert_count(0), column_count(0) {
	}

	optional_ptr<SQLiteTransaction> transaction;
	string table_name;
	SQLiteStatement statement;
	idx_t insert_count;
	//! The number of columns in the INSERT statement
	idx_t column_count;
	//! The rows of a source that reads the database
	unique_ptr<ColumnDataCollection> source_rows;
};

//! The input contains all physical columns of the table, with defaults filled in for unspecified columns
//! SQLite generated columns are hidden from "PRAGMA table_info", so they are not part of the table entry
string GetInsertSQL(SQLiteTableEntry *entry, idx_t &column_count) {
	string result;
	result = "INSERT INTO " + SQLiteUtils::WriteOptionallyQuoted(entry->name.GetIdentifierName());
	result += " (";
	column_count = 0;
	for (auto &col : entry->GetColumns().Physical()) {
		if (column_count > 0) {
			result += ", ";
		}
		result += SQLiteUtils::WriteOptionallyQuoted(col.GetName().GetIdentifierName());
		column_count++;
	}
	result += ")";
	result += " VALUES (";
	for (idx_t i = 0; i < column_count; i++) {
		if (i > 0) {
			result += ", ";
		}
		result += "?";
	}
	result += ");";
	return result;
}

static void InitializeInsert(ClientContext &context, const SQLiteInsert &insert, SQLiteInsertGlobalState &gstate) {
	SQLiteTableEntry *insert_table;
	if (!insert.table) {
		auto &schema_ref = *insert.schema.get_mutable();
		insert_table =
		    &schema_ref.CreateTable(schema_ref.GetCatalogTransaction(context), *insert.info)->Cast<SQLiteTableEntry>();
	} else {
		insert_table = &insert.table.get_mutable()->Cast<SQLiteTableEntry>();
	}
	auto &transaction = SQLiteTransaction::Get(context, insert_table->catalog);
	gstate.transaction = transaction;
	gstate.table_name = insert_table->name.GetIdentifierName();
	gstate.statement = transaction.GetDB(context).Prepare(GetInsertSQL(insert_table, gstate.column_count));
}

unique_ptr<GlobalSinkState> SQLiteInsert::GetGlobalSinkState(ClientContext &context) const {
	auto result = make_uniq<SQLiteInsertGlobalState>(context);
	if (source_reads_database) {
		result->source_rows = make_uniq<ColumnDataCollection>(context, children[0].get().GetTypes());
	}
	// the source of a CREATE TABLE AS can read the table that is replaced
	if (table || !source_reads_database) {
		InitializeInsert(context, *this, *result);
	}
	return std::move(result);
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
static void InsertRows(SQLiteInsertGlobalState &gstate, DataChunk &chunk) {
	if (chunk.ColumnCount() != gstate.column_count) {
		throw InternalException("SQLiteInsert: expected %llu input columns, got %llu", gstate.column_count,
		                        chunk.ColumnCount());
	}
	chunk.Flatten();
	auto &stmt = gstate.statement;
	for (idx_t r = 0; r < chunk.size(); r++) {
		for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
			auto &col = chunk.data[c];
			stmt.BindValue(col, c, r);
		}
		// execute and clear bindings
		stmt.Step();
		stmt.Reset();
	}
	gstate.insert_count += chunk.size();
}

SinkResultType SQLiteInsert::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<SQLiteInsertGlobalState>();
	if (gstate.source_rows) {
		gstate.source_rows->Append(chunk);
	} else {
		InsertRows(gstate, chunk);
	}
	return SinkResultType::NEED_MORE_INPUT;
}

SinkFinalizeType SQLiteInsert::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                        OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<SQLiteInsertGlobalState>();
	if (gstate.source_rows) {
		if (!table) {
			InitializeInsert(context, *this, gstate);
		}
		for (auto &chunk : gstate.source_rows->Chunks()) {
			context.InterruptCheck();
			InsertRows(gstate, chunk);
		}
	}
	return SinkFinalizeType::READY;
}

//===--------------------------------------------------------------------===//
// GetData
//===--------------------------------------------------------------------===//
SourceResultType SQLiteInsert::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                               OperatorSourceInput &input) const {
	auto &insert_gstate = sink_state->Cast<SQLiteInsertGlobalState>();
	insert_gstate.transaction->ClearRowIdInfo(insert_gstate.table_name);
	chunk.SetChildCardinality(1);
	chunk.data[0].SetValue(0, Value::BIGINT(insert_gstate.insert_count));
	FlatVector::SetSize(chunk.data[0], count_t(1));

	return SourceResultType::FINISHED;
}

//===--------------------------------------------------------------------===//
// Helpers
//===--------------------------------------------------------------------===//
string SQLiteInsert::GetName() const {
	return table ? "INSERT" : "CREATE_TABLE_AS";
}

InsertionOrderPreservingMap<string> SQLiteInsert::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Table Name"] = table ? table->name.GetIdentifierName() : info->Base().GetTableName().GetIdentifierName();
	return result;
}

//===--------------------------------------------------------------------===//
// Plan
//===--------------------------------------------------------------------===//
PhysicalOperator &AddCastToSQLiteTypes(ClientContext &context, PhysicalPlanGenerator &planner, PhysicalOperator &plan) {
	// check if we need to cast anything
	bool require_cast = false;
	auto &child_types = plan.GetTypes();
	for (auto &type : child_types) {
		auto sqlite_type = SQLiteUtils::ToSQLiteType(type);
		if (sqlite_type != type) {
			require_cast = true;
			break;
		}
	}

	if (!require_cast) {
		return plan;
	}

	vector<LogicalType> sqlite_types;
	vector<unique_ptr<Expression>> select_list;
	for (idx_t i = 0; i < child_types.size(); i++) {
		auto &type = child_types[i];
		unique_ptr<Expression> expr;
		expr = make_uniq<BoundReferenceExpression>(type, i);

		auto sqlite_type = SQLiteUtils::ToSQLiteType(type);
		if (sqlite_type != type) {
			// add a cast
			expr = BoundCastExpression::AddCastToType(context, std::move(expr), sqlite_type);
		}
		sqlite_types.push_back(std::move(sqlite_type));
		select_list.push_back(std::move(expr));
	}
	// we need to cast: add casts
	auto &proj =
	    planner.Make<PhysicalProjection>(std::move(sqlite_types), std::move(select_list), plan.estimated_cardinality);
	proj.children.push_back(plan);
	return proj;
}

//! Whether the query can read the database, "path" is its canonical path
static bool ReadsDatabase(FileSystem &fs, const PhysicalOperator &op, const string &path) {
	if (op.type == PhysicalOperatorType::CTE_SCAN) {
		// the query of the CTE can be outside of this plan
		return true;
	}
	if (op.type == PhysicalOperatorType::TABLE_SCAN) {
		auto &scan = op.Cast<PhysicalTableScan>();
		auto &name = scan.function.GetName().GetIdentifierName();
		if ((name == "sqlite_scan" || name == "sqlite_query") &&
		    fs.CanonicalizePath(scan.bind_data->Cast<SqliteBindData>().file_name) == path) {
			return true;
		}
	}
	for (auto &child : op.GetChildren()) {
		if (ReadsDatabase(fs, child.get(), path)) {
			return true;
		}
	}
	return false;
}

static bool ReadsDatabase(ClientContext &context, const PhysicalOperator &op, const string &path) {
	auto &fs = FileSystem::GetFileSystem(context);
	return ReadsDatabase(fs, op, fs.CanonicalizePath(path));
}

PhysicalOperator &SQLiteCatalog::PlanInsert(ClientContext &context, PhysicalPlanGenerator &planner, LogicalInsert &op,
                                            optional_ptr<PhysicalOperator> plan) {
	if (op.return_chunk) {
		throw BinderException("RETURNING clause not yet supported for insertion into SQLite table");
	}
	if (op.on_conflict_info.action_type != OnConflictAction::THROW) {
		throw BinderException("ON CONFLICT clause not yet supported for insertion into SQLite table");
	}

	if (!plan) {
		throw InternalException("SQLiteCatalog::PlanInsert: insert without a child plan");
	}
	auto &inner_plan = AddCastToSQLiteTypes(context, planner, *plan);
	auto &insert = planner.Make<SQLiteInsert>(op, op.table).Cast<SQLiteInsert>();
	insert.source_reads_database = ReadsDatabase(context, inner_plan, GetDBPath());
	insert.children.push_back(inner_plan);
	return insert;
}

PhysicalOperator &SQLiteCatalog::PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner,
                                                   LogicalCreateTable &op, PhysicalOperator &plan) {
	auto &inner_plan = AddCastToSQLiteTypes(context, planner, plan);
	auto &insert = planner.Make<SQLiteInsert>(op, op.schema, std::move(op.info)).Cast<SQLiteInsert>();
	insert.source_reads_database = ReadsDatabase(context, inner_plan, GetDBPath());
	insert.children.push_back(inner_plan);
	return insert;
}

} // namespace duckdb
