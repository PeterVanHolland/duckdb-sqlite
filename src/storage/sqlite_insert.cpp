#include "storage/sqlite_insert.hpp"
#include "storage/sqlite_catalog.hpp"
#include "storage/sqlite_transaction.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "sqlite_db.hpp"
#include "sqlite_stmt.hpp"

namespace duckdb {

SQLiteInsert::SQLiteInsert(PhysicalPlan &physical_plan, LogicalOperator &op, TableCatalogEntry &table,
                           vector<bool> sqlite_defaults_p)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, op.types, 1), table(&table), schema(nullptr),
      sqlite_defaults(std::move(sqlite_defaults_p)) {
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
	//! The number of input columns
	idx_t column_count;
};

//! The input contains all physical columns of the table, with defaults filled in for unspecified columns
//! SQLite generated columns are hidden from "PRAGMA table_info", so they are not part of the table entry
string GetInsertSQL(SQLiteTableEntry *entry, const vector<bool> &sqlite_defaults, idx_t &column_count) {
	string result;
	result = "INSERT INTO " + SQLiteUtils::WriteOptionallyQuoted(entry->name.GetIdentifierName());
	string names;
	column_count = 0;
	idx_t value_count = 0;
	for (auto &col : entry->GetColumns().Physical()) {
		auto index = column_count++;
		if (index < sqlite_defaults.size() && sqlite_defaults[index]) {
			// SQLite evaluates the default
			continue;
		}
		if (value_count++ > 0) {
			names += ", ";
		}
		names += SQLiteUtils::WriteOptionallyQuoted(col.GetName().GetIdentifierName());
	}
	if (value_count == 0) {
		return result + " DEFAULT VALUES;";
	}
	result += " (" + names + ")";
	result += " VALUES (";
	for (idx_t i = 0; i < value_count; i++) {
		if (i > 0) {
			result += ", ";
		}
		result += "?";
	}
	result += ");";
	return result;
}

unique_ptr<GlobalSinkState> SQLiteInsert::GetGlobalSinkState(ClientContext &context) const {
	SQLiteTableEntry *insert_table;
	if (!table) {
		auto &schema_ref = *schema.get_mutable();
		insert_table =
		    &schema_ref.CreateTable(schema_ref.GetCatalogTransaction(context), *info)->Cast<SQLiteTableEntry>();
	} else {
		insert_table = &table.get_mutable()->Cast<SQLiteTableEntry>();
	}
	auto &transaction = SQLiteTransaction::Get(context, insert_table->catalog);
	auto result = make_uniq<SQLiteInsertGlobalState>(context);
	result->transaction = transaction;
	result->table_name = insert_table->name.GetIdentifierName();
	auto sql = GetInsertSQL(insert_table, sqlite_defaults, result->column_count);
	result->statement = transaction.GetDB(context).Prepare(sql);
	return std::move(result);
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
SinkResultType SQLiteInsert::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = sink_state->Cast<SQLiteInsertGlobalState>();
	if (chunk.ColumnCount() != gstate.column_count) {
		throw InternalException("SQLiteInsert: expected %llu input columns, got %llu", gstate.column_count,
		                        chunk.ColumnCount());
	}
	chunk.Flatten();
	auto &stmt = gstate.statement;
	for (idx_t r = 0; r < chunk.size(); r++) {
		idx_t parameter = 0;
		for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
			if (c < sqlite_defaults.size() && sqlite_defaults[c]) {
				continue;
			}
			auto &col = chunk.data[c];
			stmt.BindValue(col, parameter++, r);
		}
		// execute and clear bindings
		stmt.Step();
		stmt.Reset();
	}
	gstate.insert_count += chunk.size();
	return SinkResultType::NEED_MORE_INPUT;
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
	auto sqlite_defaults = op.table.Cast<SQLiteTableEntry>().time_defaults;
	for (idx_t i = 0; i < sqlite_defaults.size(); i++) {
		// the binder moved the default of a column without a value into the plan
		sqlite_defaults[i] = sqlite_defaults[i] && i < op.bound_defaults.size() && !op.bound_defaults[i];
	}
	auto &insert = planner.Make<SQLiteInsert>(op, op.table, std::move(sqlite_defaults));
	insert.children.push_back(inner_plan);
	return insert;
}

PhysicalOperator &SQLiteCatalog::PlanCreateTableAs(ClientContext &context, PhysicalPlanGenerator &planner,
                                                   LogicalCreateTable &op, PhysicalOperator &plan) {
	auto &inner_plan = AddCastToSQLiteTypes(context, planner, plan);
	auto &insert = planner.Make<SQLiteInsert>(op, op.schema, std::move(op.info));
	insert.children.push_back(inner_plan);
	return insert;
}

} // namespace duckdb
