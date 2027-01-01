#include "storage/sqlite_transaction.hpp"
#include "storage/sqlite_capabilities.hpp"
#include "storage/sqlite_catalog.hpp"
#include "storage/sqlite_index_entry.hpp"
#include "storage/sqlite_schema_entry.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "sqlite_sql_writer.hpp"
#include "sqlite_stmt.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/default_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/main/extension_helper.hpp"

namespace duckdb {

class SQLiteViewEntry : public ViewCatalogEntry {
public:
	SQLiteViewEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateViewInfo &info,
	                unique_ptr<SelectStatement> qualified_query, bool evaluated_by_sqlite, bool casts_to_other_types,
	                bool calls_user_functions, bool has_repeated_names)
	    : ViewCatalogEntry(catalog, schema, info), evaluated_by_sqlite(evaluated_by_sqlite),
	      casts_to_other_types(casts_to_other_types), calls_user_functions(calls_user_functions),
	      has_repeated_names(has_repeated_names), qualified_query(std::move(qualified_query)) {
	}

	const SelectStatement &GetQuery() override {
		return qualified_query ? *qualified_query : ViewCatalogEntry::GetQuery();
	}

	const bool evaluated_by_sqlite;
	//! Whether DuckDB casts a value of the view to a type that SQLite does not have, SQLite casts it to a number
	const bool casts_to_other_types;
	//! Whether DuckDB calls a macro or another function of the user for the view
	const bool calls_user_functions;
	//! Whether the view has repeated columns, DuckDB and SQLite give them other names
	const bool has_repeated_names;

private:
	//! The query with the full names of its tables, not set if SQLite evaluates the view
	const unique_ptr<SelectStatement> qualified_query;
};

class SQLiteCatalogMap {
public:
	optional_ptr<CatalogEntry> InsertEntry(const string &entry_name, unique_ptr<CatalogEntry> entry);
	optional_ptr<CatalogEntry> GetEntry(const string &entry_name);
	void EraseEntry(const string &entry_name);
	void Clear();
	void ClearRowIdInfo();
	void ClearRowIdInfo(const string &table_name);

private:
	mutex lock;
	case_insensitive_map_t<unique_ptr<CatalogEntry>> catalog_entries;
	// a running statement can still use these entries
	vector<unique_ptr<CatalogEntry>> erased_entries;
};

optional_ptr<CatalogEntry> SQLiteCatalogMap::InsertEntry(const string &entry_name,
                                                         unique_ptr<CatalogEntry> catalog_entry) {
	lock_guard<mutex> guard(lock);
	auto entry = catalog_entries.find(entry_name);
	if (entry != catalog_entries.end()) {
		return entry->second.get();
	}
	auto &result = *catalog_entry;
	catalog_entries[entry_name] = std::move(catalog_entry);
	return result;
}

optional_ptr<CatalogEntry> SQLiteCatalogMap::GetEntry(const string &entry_name) {
	lock_guard<mutex> guard(lock);
	auto entry = catalog_entries.find(entry_name);
	if (entry != catalog_entries.end()) {
		return entry->second.get();
	}
	return nullptr;
}

void SQLiteCatalogMap::EraseEntry(const string &entry_name) {
	lock_guard<mutex> guard(lock);
	for (auto entry = catalog_entries.begin(); entry != catalog_entries.end();) {
		// any view can read the erased table or view
		if (entry->second->type == CatalogType::VIEW_ENTRY || StringUtil::CIEquals(entry->first, entry_name)) {
			erased_entries.push_back(std::move(entry->second));
			entry = catalog_entries.erase(entry);
		} else {
			++entry;
		}
	}
}

void SQLiteCatalogMap::Clear() {
	lock_guard<mutex> guard(lock);
	for (auto &entry : catalog_entries) {
		erased_entries.push_back(std::move(entry.second));
	}
	catalog_entries.clear();
}

void SQLiteCatalogMap::ClearRowIdInfo() {
	lock_guard<mutex> guard(lock);
	for (auto &entry : catalog_entries) {
		if (entry.second->type == CatalogType::TABLE_ENTRY) {
			entry.second->Cast<SQLiteTableEntry>().ClearRowIdInfo();
		}
	}
}

void SQLiteCatalogMap::ClearRowIdInfo(const string &table_name) {
	lock_guard<mutex> guard(lock);
	auto entry = catalog_entries.find(table_name);
	if (entry != catalog_entries.end() && entry->second->type == CatalogType::TABLE_ENTRY) {
		entry->second->Cast<SQLiteTableEntry>().ClearRowIdInfo();
	}
}

SQLiteTransaction::SQLiteTransaction(SQLiteCatalog &sqlite_catalog, TransactionManager &manager, Context &context)
    : Transaction(manager, context), sqlite_catalog(sqlite_catalog), db(nullptr) {
	if (sqlite_catalog.InMemory()) {
		db = sqlite_catalog.GetInMemoryDatabase();
		initialized.store(true, std::memory_order_release);
	}
	// on-disk database - defer the connection open and BEGIN to the first GetDB(). A remote open
	// issues uncached network probes (the -wal/-journal sidecar HEADs); deferring runs that I/O on
	// first use rather than eagerly in StartTransaction, and skips it for a database that is attached
	// but never accessed.
	catalog_map = make_uniq<SQLiteCatalogMap>();
}

SQLiteTransaction::~SQLiteTransaction() {
	sqlite_catalog.ReleaseInMemoryDatabase();
}

void SQLiteTransaction::Start() {
	// In-memory transactions begin here; on-disk transactions are deferred (db is not yet
	// open) so this is a no-op for them and BEGIN runs in GetDB() on first use.
	if (initialized.load(std::memory_order_acquire) && !started) {
		db->Execute("BEGIN TRANSACTION");
		started = true;
	}
}
void SQLiteTransaction::Commit() {
	// Skip when the transaction never began (e.g. a remote DB attached but never queried).
	if (started) {
		db->Execute("COMMIT");
	}
}
void SQLiteTransaction::Rollback() {
	if (started) {
		db->Execute("ROLLBACK");
	}
}

SQLiteDB &SQLiteTransaction::GetDB(ClientContext &context) {
	// Fast path: in-memory databases are initialized in the constructor.
	if (initialized.load(std::memory_order_acquire)) {
		return *db;
	}
	// Slow path (on-disk only): open the connection and begin the transaction on first use, outside
	// the MetaTransaction lock. A per-transaction lock guards the init (parallel scans may race it).
	lock_guard<mutex> guard(init_lock);
	if (!initialized.load(std::memory_order_relaxed)) {
		auto new_db = SQLiteDB::Open(sqlite_catalog.path, sqlite_catalog.options, context, true);
		new_db.Execute("BEGIN TRANSACTION");
		owned_db = std::move(new_db);
		db = &owned_db;
		// Set started before publishing initialized: the release-store on initialized also makes
		// this plain write visible to any thread that later observes initialized via acquire.
		started = true;
		initialized.store(true, std::memory_order_release);
	}
	return *db;
}

SQLiteTransaction &SQLiteTransaction::Get(ClientContext &context, Catalog &catalog) {
	return Transaction::Get(context, catalog).Cast<SQLiteTransaction>();
}

void ExtractColumnIds(const ParsedExpression &expr, TableCatalogEntry &table, CreateIndexInfo &info) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto &colname = colref.GetColumnName();
		if (!table.ColumnExists(Identifier(colname))) {
			// e.g. a generated column
			throw BinderException("DuckDB does not read the indexed column %s of SQLite table %s", colname, table.name);
		}
		auto &column_def = table.GetColumn(Identifier(colname));
		auto index = column_def.Oid();
		if (std::find(info.column_ids.begin(), info.column_ids.end(), index) == info.column_ids.end()) {
			info.column_ids.push_back(index);
		}
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { ExtractColumnIds(child, table, info); });
}

unique_ptr<CreateIndexInfo> FromCreateIndex(ClientContext &context, SQLiteDB &db, const string &index_name,
                                            TableCatalogEntry &table, string sql) {
	// parse the SQL statement
	auto parser = Parser::GetBuiltinParser();
	try {
		parser.ParseQuery(sql);
	} catch (std::exception &ex) {
		// DuckDB does not support all of the syntax of SQLite, such as [quoted names]
		vector<string> column_names;
		bool unique;
		if (!db.TryGetIndexColumns(index_name, table.name.GetIdentifierName(), column_names, unique)) {
			throw;
		}
		auto info = make_uniq<CreateIndexInfo>();
		info->SetIndexName(Identifier(index_name));
		info->table = table.name;
		info->index_type = "ART";
		info->constraint_type = unique ? IndexConstraintType::UNIQUE : IndexConstraintType::NONE;
		for (auto &column_name : column_names) {
			info->expressions.push_back(make_uniq<ColumnRefExpression>(Identifier(column_name)));
			info->parsed_expressions.push_back(make_uniq<ColumnRefExpression>(Identifier(column_name)));
			ExtractColumnIds(*info->expressions.back(), table, *info);
		}
		info->sql = std::move(sql);
		return info;
	}

	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT) {
		throw BinderException("Failed to create index from SQL string - \"%s\" - statement did not contain a single "
		                      "CREATE INDEX statement",
		                      sql);
	}
	auto &create_statement = parser.statements[0]->Cast<CreateStatement>();
	if (create_statement.info->type != CatalogType::INDEX_ENTRY) {
		throw BinderException(
		    "Failed to create view from SQL string - \"%s\" - view did not contain a CREATE INDEX statement", sql);
	}
	auto info = unique_ptr_cast<CreateInfo, CreateIndexInfo>(std::move(create_statement.info));
	info->sql = std::move(sql);
	for (auto &expr : info->expressions) {
		ExtractColumnIds(*expr, table, *info);
	}
	return info;
}

static unique_ptr<CreateViewInfo> ParseCreateView(ClientContext &context, const string &sql) {
	Parser parser(context);
	parser.ParseQuery(sql);
	if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT ||
	    parser.statements[0]->Cast<CreateStatement>().info->type != CatalogType::VIEW_ENTRY) {
		throw BinderException("Failed to create view from SQL string - \"%s\"", sql);
	}
	auto &create_statement = parser.statements[0]->Cast<CreateStatement>();
	return unique_ptr_cast<CreateInfo, CreateViewInfo>(std::move(create_statement.info));
}

//! Get the query of a view with full table names, so that it does not read other tables of the session
static unique_ptr<SelectStatement> QualifyViewQuery(ClientContext &context, SQLiteCatalog &catalog, SQLiteDB &db,
                                                    SQLiteCatalogMap &catalog_map, const CreateViewInfo &info) {
	auto query = unique_ptr_cast<SQLStatement, SelectStatement>(info.query->Copy());
	vector<pair<reference<ParsedExpression>, Identifier>> column_names;
	ParsedExpressionIterator::EnumerateQueryNodes(*query->node, [&](QueryNode &node) {
		if (node.type == QueryNodeType::SELECT_NODE) {
			for (auto &expr : node.Cast<SelectNode>().select_list) {
				column_names.emplace_back(*expr, expr->GetName());
			}
		}
	});
	SQLiteSQLWriter::EnumerateTables(*query->node, [&](BaseTableRef &table) {
		auto name = table.Table();
		if (name != info.GetViewName()) {
			if (catalog_map.GetEntry(name.GetIdentifierName()) ||
			    db.GetEntryType(name.GetIdentifierName()) != CatalogType::INVALID) {
				table.SetQualifiedName(catalog.GetMainSchema().GetQualifiedName(name));
				return;
			}
			optional_ptr<CatalogEntry> session_entry;
			try {
				EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, QualifiedName(name));
				session_entry = Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL);
			} catch (std::exception &) {
				// a view of another database that cannot be read
			}
			// a view of DuckDB, e.g. duckdb_tables, or the path of a file
			if (session_entry ? session_entry->internal : ExtensionHelper::IsFullPath(name.GetIdentifierName())) {
				return;
			}
		}
		// DuckDB cannot bind this clause, so the view fails unless the table is in a CTE that is not used
		table.at_clause = make_uniq<AtClause>(Identifier("VERSION"), make_uniq<DefaultExpression>());
	});
	for (auto &column : column_names) {
		// the text of an expression is its name when it has no alias
		if (column.first.get().GetName() != column.second) {
			column.first.get().SetAlias(column.second);
		}
	}
	return query;
}

//! SQLite reads a name in double quotes that it cannot find as a string, but not a name in backticks
static string QuoteNamesWithBackticks(const string &sql) {
	string result;
	auto tokens = Parser::Tokenize(sql);
	for (idx_t t = 0; t < tokens.size(); t++) {
		auto end = t + 1 < tokens.size() ? tokens[t + 1].start : sql.size();
		auto token = sql.substr(tokens[t].start, end - tokens[t].start);
		if (token[0] == '"') {
			auto name_end = token.rfind('"');
			auto name = StringUtil::Replace(token.substr(1, name_end - 1), "\"\"", "\"");
			token = SQLiteUtils::WriteQuotedAndEscaped(name, '`') + token.substr(name_end + 1);
		}
		result += token;
	}
	return result;
}

static bool HasRepeatedNames(vector<Identifier> names, const vector<Identifier> &aliases = {}) {
	std::copy(aliases.begin(), aliases.end(), names.begin());
	return identifier_set_t(names.begin(), names.end()).size() < names.size();
}

//! Whether SQLite casts to this type like DuckDB, it casts to a number for a name that it does not know
static bool IsSQLiteType(const TypeExpression &type) {
	auto name = StringUtil::Lower(type.GetTypeName().GetIdentifierName());
	auto resolved_type = SQLiteCapabilities::ResolveType(type);
	switch (resolved_type.id()) {
	case LogicalTypeId::VARCHAR:
		return SQLiteUtils::HasTextAffinity(name);
	case LogicalTypeId::BLOB:
		return name == "blob";
	case LogicalTypeId::DATE:
	case LogicalTypeId::BOOLEAN:
		// date(x) and x IS TRUE are casts for DuckDB without a type in the SQL
		return !type.HasQueryLocation();
	default:
		return resolved_type.IsNumeric();
	}
}

//! Whether this is a VALUES list that DuckDB printed, it adds another subquery each time it prints the list
static bool IsPrintedValuesList(const TableRef &ref) {
	if (ref.type != TableReferenceType::SUBQUERY || ref.alias != "valueslist") {
		return false;
	}
	auto &node = *ref.Cast<SubqueryRef>().subquery->node;
	return node.type == QueryNodeType::SELECT_NODE &&
	       node.Cast<SelectNode>().from_table->type == TableReferenceType::EXPRESSION_LIST;
}

//! Whether DuckDB prints an expression in parentheses that other programs do not write
static bool IsPrintedInParentheses(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BETWEEN:
	case ExpressionClass::CASE:
	case ExpressionClass::COMPARISON:
	case ExpressionClass::CONJUNCTION:
		return true;
	case ExpressionClass::FUNCTION: {
		// DuckDB 1.x has no parentheses around a prefix operator
		auto &function = expr.Cast<FunctionExpression>();
		return function.IsOperator() && function.GetArguments().size() > 1;
	}
	case ExpressionClass::OPERATOR:
		switch (expr.GetExpressionType()) {
		case ExpressionType::COMPARE_IN:
		case ExpressionType::COMPARE_NOT_IN:
		case ExpressionType::OPERATOR_NOT:
		case ExpressionType::OPERATOR_IS_NULL:
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return true;
		default:
			return false;
		}
	default:
		return false;
	}
}

//! Finds out what a view reads and computes, to decide whether SQLite can evaluate it instead of DuckDB
class SQLiteViewQuery {
public:
	SQLiteViewQuery(ClientContext &context, SQLiteDB &db, SQLiteCatalogMap &catalog_map, const CreateViewInfo &info);

	//! Whether the view reads a view that SQLite evaluates
	bool reads_sqlite_view = false;
	//! Whether the view does more than to sort, group, count or rank the rows of such views
	bool computes_values = false;
	//! Whether the view casts a value to a type that SQLite does not have, SQLite casts it to a number
	bool casts_to_other_types = false;
	//! Whether the view calls a macro or another function of the user
	bool calls_user_functions = false;
	//! Whether DuckDB printed a VALUES list of the view
	bool has_printed_values = false;
	//! Whether the view has an expression that is written in another way for SQLite
	bool has_duckdb_expressions = false;

private:
	void VisitNode(QueryNode &query);
	void VisitExpression(ParsedExpression &expr);
	//! Whether DuckDB calls one of these functions and not a macro with the same name
	bool IsBuiltinFunction(const QualifiedName &name, const case_insensitive_set_t &functions);

	ClientContext &context;
	SQLiteCapabilities capabilities;
	const CreateViewInfo &info;
	identifier_set_t cte_names;
};

SQLiteViewQuery::SQLiteViewQuery(ClientContext &context, SQLiteDB &db, SQLiteCatalogMap &catalog_map,
                                 const CreateViewInfo &info)
    : context(context), info(info) {
	auto &view_node = *info.query->node;
	VisitNode(view_node);
	for (auto &name : cte_names) {
		// DuckDB and SQLite can read another table for the name of a CTE
		auto type = db.GetEntryType(name.GetIdentifierName());
		computes_values |= type == CatalogType::TABLE_ENTRY || type == CatalogType::VIEW_ENTRY;
	}
	SQLiteSQLWriter::EnumerateTables(view_node, [&](BaseTableRef &table) {
		auto entry = catalog_map.GetEntry(table.Table().GetIdentifierName());
		if (entry && entry->type == CatalogType::VIEW_ENTRY) {
			auto &view = entry->Cast<SQLiteViewEntry>();
			reads_sqlite_view |= view.evaluated_by_sqlite;
			computes_values |= !view.evaluated_by_sqlite || view.has_repeated_names;
			casts_to_other_types |= view.casts_to_other_types;
			calls_user_functions |= view.calls_user_functions;
			auto columns = view.GetColumnInfo();
			if (!columns) {
				// SQLite cannot read the view, so its types are not known
				computes_values = true;
				return;
			}
			for (auto &type : columns->types) {
				// SQLite compares the values as they are, DuckDB converts them to such a type first
				computes_values |= type != LogicalType::VARCHAR;
			}
		} else {
			computes_values = true;
		}
	});
}

void SQLiteViewQuery::VisitNode(QueryNode &query) {
	auto visit_ref = [&](TableRef &ref) {
		computes_values |= !capabilities.SupportsPushdown(ref);
		if (ref.type == TableReferenceType::JOIN) {
			computes_values |= ref.Cast<JoinRef>().ref_type != JoinRefType::CROSS;
		}
		// DuckDB casts the values of a list to one type
		computes_values |= ref.type == TableReferenceType::EXPRESSION_LIST;
		has_printed_values |= IsPrintedValuesList(ref);
	};
	auto visit_node = [&](QueryNode &node) {
		computes_values |= !capabilities.SupportsPushdown(node);
		for (auto &cte : node.cte_map.map) {
			cte_names.insert(cte.first);
			computes_values |= HasRepeatedNames(cte.second->aliases);
		}
		if (node.type != QueryNodeType::SELECT_NODE) {
			return;
		}
		auto &select = node.Cast<SelectNode>();
		computes_values |= select.where_clause || select.having;
		if (&node == info.query->node.get()) {
			for (auto &expr : select.select_list) {
				// DuckDB sorts by the last column with this name, SQLite by the first
				computes_values |=
				    expr->HasAlias() && std::count(info.names.begin(), info.names.end(), expr->GetAlias()) > 1;
			}
			return;
		}
		// DuckDB and SQLite give other names to repeated columns
		identifier_set_t names;
		for (auto &expr : select.select_list) {
			auto is_star = expr->GetExpressionClass() == ExpressionClass::STAR;
			computes_values |=
			    !names.insert(expr->GetName()).second ||
			    (is_star && (select.select_list.size() > 1 || select.from_table->type == TableReferenceType::JOIN));
		}
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    query, [&](unique_ptr<ParsedExpression> &expr) { VisitExpression(*expr); }, visit_ref, visit_node);
}

bool SQLiteViewQuery::IsBuiltinFunction(const QualifiedName &name, const case_insensitive_set_t &functions) {
	EntryLookupInfo lookup(CatalogType::SCALAR_FUNCTION_ENTRY, name);
	auto entry = Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL);
	calls_user_functions |= entry && !entry->internal;
	return entry && entry->internal && functions.count(entry->name.GetIdentifierName()) > 0;
}

void SQLiteViewQuery::VisitExpression(ParsedExpression &expr) {
	computes_values |= !capabilities.SupportsPushdown(expr);
	has_duckdb_expressions |= IsPrintedInParentheses(expr);
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::STAR:
		break;
	case ExpressionClass::CONSTANT: {
		// SQLite reads other numbers as a double, and true as a column if there is one with this name
		auto type = expr.Cast<ConstantExpression>().GetLiteral().ToValue().type();
		computes_values |= type != LogicalType::INTEGER && type != LogicalType::BIGINT &&
		                   type != LogicalType::VARCHAR && type != LogicalType::SQLNULL;
		break;
	}
	case ExpressionClass::SUBQUERY: {
		auto &node = *expr.Cast<SubqueryExpression>().SubqueryMutable()->node;
		// SQLite takes the first row of a scalar subquery with more rows
		computes_values |= !SQLiteSQLWriter::ReturnsSingleRow(node);
		VisitNode(node);
		break;
	}
	case ExpressionClass::FUNCTION: {
		static const case_insensitive_set_t FUNCTIONS = {"count", "min", "max"};
		auto &function = expr.Cast<FunctionExpression>();
		computes_values |= !IsBuiltinFunction(function.GetQualifiedName(), FUNCTIONS) ||
		                   function.GetArguments().size() > 1 || function.Filter();
		// the format is the first argument for SQLite
		has_duckdb_expressions |=
		    function.FunctionName() == "strftime" && function.GetArguments().size() == 2 &&
		    function.GetArguments()[1].GetExpression().GetExpressionClass() == ExpressionClass::CONSTANT;
		break;
	}
	case ExpressionClass::WINDOW: {
		static const case_insensitive_set_t FUNCTIONS = {
		    "count", "min", "max", "row_number", "rank", "dense_rank", "first_value", "last_value", "lag", "lead"};
		auto &window = expr.Cast<WindowExpression>();
		// DuckDB casts the default of lag and lead
		computes_values |= !IsBuiltinFunction(window.GetQualifiedName(), FUNCTIONS) ||
		                   window.GetArguments().size() > 2 || window.Filter();
		break;
	}
	case ExpressionClass::CAST:
		computes_values = true;
		casts_to_other_types |= !IsSQLiteType(expr.Cast<CastExpression>().TargetType());
		break;
	default:
		computes_values = true;
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { VisitExpression(child); });
}

//! Get the place of each pair of parentheses of a view and a hash of what it encloses, without spaces and quotes
static vector<hash_t> GetParentheses(const string &sql, bool skip_optional = false) {
	struct Parentheses {
		idx_t start;
		hash_t content;
		bool follows_not;
		bool is_optional;
	};
	vector<hash_t> result;
	vector<Parentheses> open(1);
	idx_t position = 0;
	string previous_token;
	auto tokens = Parser::Tokenize(sql);
	for (idx_t t = 0; t < tokens.size(); t++) {
		auto end = t + 1 < tokens.size() ? tokens[t + 1].start : sql.size();
		auto token = sql.substr(tokens[t].start, end - tokens[t].start);
		StringUtil::Trim(token);
		auto &current = open.back();
		// DuckDB 1.x has no parentheses around a prefix operator, a join and a negated IN
		if (token == "(") {
			current.is_optional |= position == current.start + 1 &&
			                       (previous_token == "-" || previous_token == "+" || previous_token == "~");
			open.push_back({position, 0, previous_token == "NOT", false});
		} else if (token == ")" && open.size() > 1) {
			if (!skip_optional || !current.is_optional) {
				result.push_back(current.start);
				result.push_back(current.content);
			}
			open[open.size() - 2].content += current.content;
			open.pop_back();
		} else {
			current.is_optional |= token == "JOIN" || (token == "IN" && current.follows_not);
			for (auto c : token) {
				if (c == '"' || StringUtil::CharacterIsSpace(c)) {
					continue;
				}
				current.content += Hash(c);
				// DuckDB 1.x prints the NOT of a negated IN behind the value
				position += token == "NOT" ? 0 : 1;
			}
		}
		previous_token = std::move(token);
	}
	result.push_back(open[0].content);
	return result;
}

//! Whether DuckDB wrote the SQL of a view, its versions print other spaces, quotes and parentheses
static bool IsWrittenByDuckDB(const string &sql, CreateViewInfo &info, const SQLiteViewQuery &query) {
	if (query.has_printed_values || StringUtil::EndsWith(sql, DUCKDB_VIEW_COMMENT)) {
		return true;
	}
	if (!query.has_duckdb_expressions) {
		return false;
	}
	auto printed = GetCreateViewSQL(info);
	// earlier versions print no comment
	auto parentheses = GetParentheses(sql + DUCKDB_VIEW_COMMENT);
	return parentheses == GetParentheses(printed) || parentheses == GetParentheses(printed, true);
}

static void SetSQLiteOrder(vector<OrderByNode> &orders) {
	for (auto &order : orders) {
		if (order.type == OrderType::ORDER_DEFAULT) {
			order.type = OrderType::ASCENDING;
		}
		if (order.null_order == OrderByNullType::ORDER_DEFAULT) {
			auto is_ascending = order.type == OrderType::ASCENDING;
			order.null_order = is_ascending ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST;
		}
	}
}

static void SetSQLiteOrder(QueryNode &query);

static void SetSQLiteOrder(ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		SetSQLiteOrder(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node);
		break;
	case ExpressionClass::FUNCTION: {
		auto &order = expr.Cast<FunctionExpression>().OrderByMutable();
		if (order) {
			SetSQLiteOrder(order->orders);
		}
		break;
	}
	case ExpressionClass::WINDOW:
		SetSQLiteOrder(expr.Cast<WindowExpression>().OrderByMutable());
		break;
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [](ParsedExpression &child) { SetSQLiteOrder(child); });
}

//! SQLite sorts NULL as the smallest value
static void SetSQLiteOrder(QueryNode &query) {
	auto visit_node = [](QueryNode &node) {
		for (auto &modifier : node.modifiers) {
			if (modifier->type == ResultModifierType::ORDER_MODIFIER) {
				SetSQLiteOrder(modifier->Cast<OrderModifier>().orders);
			}
		}
	};
	auto visit_expression = [](unique_ptr<ParsedExpression> &expr) {
		auto name = expr->GetName();
		SetSQLiteOrder(*expr);
		if (expr->GetName() != name) {
			// a column without an alias has its expression as the name
			expr->SetAlias(name);
		}
	};
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    query, visit_expression, [](TableRef &) {}, visit_node);
}

//! Get the program that SQLite compiles a query to, empty if it cannot prepare the query
static vector<string> GetProgram(SQLiteDB &db, const string &sql) {
	vector<string> program;
	SQLiteStatement stmt;
	if (!db.TryPrepare("EXPLAIN " + sql, stmt)) {
		return program;
	}
	while (stmt.Step()) {
		auto instruction = stmt.GetValue<string>(1);
		// the fourth operand of this instruction has the number of a subquery
		idx_t operands_end = instruction == "BeginSubrtn" ? 5 : 7;
		for (idx_t c = 2; c < operands_end; c++) {
			if (stmt.GetType(c) != SQLITE_NULL) {
				instruction += " " + to_string(c) + "=" + stmt.GetValue<string>(c);
			}
		}
		program.push_back(std::move(instruction));
	}
	return program;
}

//! Whether a view has the same rows for DuckDB and SQLite, which compiles both queries to the same program then
static bool HasSameRows(ClientContext &context, SQLiteCatalog &catalog, SQLiteDB &db, const string &view_sql,
                        const CreateViewInfo &info) {
	if (!catalog.HasUTF8Encoding(context) || !Settings::Get<DefaultCollationSetting>(context).empty()) {
		// DuckDB compares strings in another way
		return false;
	}
	auto node = info.query->node->Copy();
	SQLiteSQLWriter::ComparedView view;
	auto get_program = [&](const string &collation) {
		view = SQLiteSQLWriter::ComparedView();
		view.collation = collation;
		auto sql = SQLiteSQLWriter::WriteViewQuery(context, catalog, *node, view);
		string error;
		return !sql.empty() && db.TryPrepareStrict(sql, error) ? GetProgram(db, sql) : vector<string>();
	};
	auto program = get_program("");
	if (program.empty() || program != GetProgram(db, view_sql)) {
		return false;
	}
	if (!view.has_other_comparison) {
		return true;
	}
	// the collation of a column only changes the program if the view compares the column
	program = get_program("BINARY");
	return !program.empty() && program == get_program("RTRIM");
}

//! Whether DuckDB computes a date that is a number in SQLite
static bool ComputesDates(const Expression &expr, bool is_compared = false) {
	bool result = false;
	auto is_comparison =
	    BoundComparisonExpression::IsComparison(expr) || expr.GetExpressionType() == ExpressionType::COMPARE_IN;
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { result |= ComputesDates(child, is_comparison); });
	if (result || !expr.GetReturnType().IsTemporal()) {
		return result;
	}
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_AGGREGATE:
		return expr.Cast<BoundAggregateExpression>().Function().GetName() == "avg";
	case ExpressionClass::BOUND_WINDOW: {
		auto &aggregate = expr.Cast<BoundWindowExpression>().AggregateFunction();
		return aggregate && aggregate->GetName() == "avg";
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &function = expr.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(function)) {
			// a set operation casts the numbers that it combines with dates
			auto source_type = BoundCastExpression::SourceType(function);
			return !is_compared && (source_type.IsNumeric() || source_type.id() == LogicalTypeId::BOOLEAN);
		}
		return function.Function().GetName() == "+" || function.Function().GetName() == "-";
	}
	default:
		return false;
	}
}

static bool ComputesDates(const LogicalOperator &op) {
	bool result = false;
	auto is_join = op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *expr) { result |= ComputesDates(**expr, is_join); });
	for (auto &child : op.children) {
		result |= ComputesDates(*child);
	}
	return result;
}

static bool HasCorrelatedSubquery(const LogicalOperator &op) {
	bool result = op.type == LogicalOperatorType::LOGICAL_DEPENDENT_JOIN;
	for (auto &child : op.children) {
		result |= HasCorrelatedSubquery(*child);
	}
	return result;
}

//! Get the type of a column that SQLite computes for a view of another program
static LogicalType GetComputedType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::SQLNULL:
		return type;
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
		return LogicalType::BIGINT;
	case LogicalTypeId::DECIMAL:
		return LogicalType::DOUBLE;
	case LogicalTypeId::TIMESTAMP_TZ:
		// SQLite has the current time in UTC
		return LogicalType::TIMESTAMP;
	case LogicalTypeId::TIME_TZ:
		return LogicalType::TIME;
	default:
		// SQLite has numbers of 8 bytes and no type for JSON, a list of max(a, 2) or the row of a table
		return SQLiteUtils::ToSQLiteType(type);
	}
}

//! Get the arguments of sqlite_query that keep the names and the types of the columns of a view
static bool TryGetColumnArguments(SQLiteStatement &stmt, const CreateViewInfo &info, bool written_by_duckdb,
                                  string &arguments) {
	if (stmt.GetColumnCount() != info.types.size()) {
		return false;
	}
	auto names = BindContext::AliasColumnNames(info.GetQualifiedName().Name(), info.names, info.aliases);
	vector<string> column_types;
	vector<string> column_names;
	for (idx_t c = 0; c < info.types.size(); c++) {
		auto type = written_by_duckdb ? info.types[c] : GetComputedType(info.types[c]);
		switch (type.id()) {
		case LogicalTypeId::DATE:
		case LogicalTypeId::TIME:
		case LogicalTypeId::TIMESTAMP:
		case LogicalTypeId::SQLNULL:
		case LogicalTypeId::BOOLEAN:
		case LogicalTypeId::VARCHAR:
		case LogicalTypeId::BLOB:
			break;
		default:
			if (!type.IsNumeric()) {
				return false;
			}
			break;
		}
		column_types.push_back(SQLString::ToString(type.ToString()));
		column_names.push_back(SQLString::ToString(names[c].GetIdentifierName()));
	}
	arguments = StringUtil::Format(", column_types := [%s], column_names := [%s], check_integers := true",
	                               StringUtil::Join(column_types, ", "), StringUtil::Join(column_names, ", "));
	return true;
}

static bool TryEvaluateInSQLite(ClientContext &context, SQLiteCatalog &catalog, SQLiteDB &db,
                                const SQLiteViewQuery &query, const string &sql, const string &view_sql,
                                CreateViewInfo &info, SelectStatement &qualified_query, string &arguments) {
	auto written_by_duckdb = IsWrittenByDuckDB(sql, info, query);
	if (written_by_duckdb && !query.reads_sqlite_view) {
		return false;
	}
	SQLiteStatement stmt;
	if (!db.TryPrepare(view_sql, stmt)) {
		return false;
	}
	if (!written_by_duckdb) {
		SetSQLiteOrder(*info.query->node);
		SetSQLiteOrder(*qualified_query.node);
	}
	if (query.casts_to_other_types) {
		return false;
	}
	if (!query.reads_sqlite_view && !query.calls_user_functions && HasSameRows(context, catalog, db, view_sql, info)) {
		return false;
	}
	if (written_by_duckdb) {
		if (query.computes_values) {
			return false;
		}
		auto node = info.query->node->Copy();
		SQLiteSQLWriter::EnumerateTables(*node, [](BaseTableRef &table) {
			// a view does not read a temporary table with this name
			table.SetQualifiedName(QualifiedName::FromCatalogSchema(DEFAULT_SCHEMA, {}, table.Table()));
		});
		SQLiteStatement printed_stmt;
		if (!db.TryPrepare(QuoteNamesWithBackticks(node->ToString()), printed_stmt)) {
			return false;
		}
	}
	if (!TryGetColumnArguments(stmt, info, written_by_duckdb, arguments)) {
		return false;
	}
	auto statement = qualified_query.Copy();
	auto binder = Binder::CreateBinder(context);
	binder->SetSearchPath(catalog, DEFAULT_SCHEMA);
	auto plan = binder->Bind(*statement).plan;
	// an aggregate of the outer query does not make its subquery return a single row
	return !ComputesDates(*plan) && !(written_by_duckdb && HasCorrelatedSubquery(*plan));
}

//! Whether neither DuckDB nor SQLite could read the view when it was loaded
static bool IsUnreadableView(CatalogEntry &entry) {
	return entry.type == CatalogType::VIEW_ENTRY && !entry.Cast<ViewCatalogEntry>().GetColumnInfo();
}

optional_ptr<CatalogEntry> SQLiteTransaction::GetCatalogEntry(ClientContext &context, const string &entry_name) {
	auto entry = catalog_map->GetEntry(entry_name);
	if (entry && !IsUnreadableView(*entry)) {
		return entry;
	}
	// catalog entry not found - look up table in main SQLite database
	auto type = GetDB(context).GetEntryType(entry_name);
	if (type == CatalogType::INVALID) {
		// no table or view found
		return nullptr;
	}
	unique_ptr<CatalogEntry> result;
	switch (type) {
	case CatalogType::TABLE_ENTRY: {
		CreateTableInfo info(sqlite_catalog.GetMainSchema(), Identifier(entry_name));
		bool all_varchar = SQLiteUtils::AllVarchar(context);
		vector<bool> utf8_text_affinity;
		SQLiteTableShape shape;
		GetDB(context).GetTableInfo(entry_name, sqlite_catalog.HasUTF8Encoding(context), info.columns, info.constraints,
		                            all_varchar, utf8_text_affinity, shape);
		D_ASSERT(!info.columns.empty());

		auto table = make_uniq<SQLiteTableEntry>(sqlite_catalog, sqlite_catalog.GetMainSchema(), info, all_varchar,
		                                         std::move(utf8_text_affinity), std::move(shape));
		if (sqlite_catalog.options.remote_pushdown) {
			// the SQL of remote pushdown depends on these, the indexes are read when it needs them
			table->LoadPushdownInfo(GetDB(context));
		}
		result = std::move(table);
		break;
	}
	case CatalogType::VIEW_ENTRY: {
		auto &sqlite_db = GetDB(context);
		string sql;
		sqlite_db.GetViewInfo(entry_name, sql);

		unique_ptr<CreateViewInfo> view_info;
		unique_ptr<SelectStatement> qualified_query;
		try {
			auto info = ParseCreateView(context, sql);
			qualified_query = QualifyViewQuery(context, sqlite_catalog, sqlite_db, *catalog_map, *info);
			Binder::BindView(context, *qualified_query, sqlite_catalog.GetName(), {sqlite_catalog.GetMainSchema().name},
			                 nullptr, info->aliases, info->types, info->names);
			view_info = std::move(info);
		} catch (std::exception &) {
			// DuckDB cannot bind the view, so SQLite evaluates it
		}
		auto view_sql = "SELECT * FROM main." + SQLiteUtils::WriteOptionallyQuoted(entry_name);
		string arguments;
		bool evaluated_by_sqlite = !view_info;
		bool casts_to_other_types = false;
		bool calls_user_functions = false;
		bool has_repeated_names = false;
		if (view_info) {
			// DuckDB would compare the numbers of a view that SQLite evaluates as text
			SQLiteViewQuery query(context, sqlite_db, *catalog_map, *view_info);
			evaluated_by_sqlite = TryEvaluateInSQLite(context, sqlite_catalog, sqlite_db, query, sql, view_sql,
			                                          *view_info, *qualified_query, arguments);
			casts_to_other_types = query.casts_to_other_types;
			calls_user_functions = query.calls_user_functions;
			has_repeated_names = HasRepeatedNames(view_info->names, view_info->aliases);
		}
		if (evaluated_by_sqlite) {
			auto view_def = StringUtil::Format(
			    "CREATE VIEW %s AS FROM sqlite_query(%s, %s%s)", SQLIdentifier(entry_name),
			    SQLString(sqlite_catalog.GetName().GetIdentifierName()), SQLString(view_sql), arguments);
			try {
				view_info = CreateViewInfo::FromCreateView(context, sqlite_catalog.GetMainSchema(), view_def);
			} catch (std::exception &) {
				// SQLite cannot read the view either, it stays unbound and a read of it raises the error
				view_info = ParseCreateView(context, view_def);
			}
			qualified_query.reset();
		}
		view_info->internal = false;
		result = make_uniq<SQLiteViewEntry>(sqlite_catalog, sqlite_catalog.GetMainSchema(), *view_info,
		                                    std::move(qualified_query), evaluated_by_sqlite, casts_to_other_types,
		                                    calls_user_functions, has_repeated_names);
		break;
	}
	case CatalogType::INDEX_ENTRY: {
		string table_name;
		string sql;
		GetDB(context).GetIndexInfo(entry_name, sql, table_name);
		if (sql.empty()) {
			throw InternalException("SQL is empty");
		}
		auto &table = GetCatalogEntry(context, table_name)->Cast<TableCatalogEntry>();
		auto index_info = FromCreateIndex(context, GetDB(context), entry_name, table, std::move(sql));
		index_info->SetQualifiedName(QualifiedName(sqlite_catalog.GetName(), index_info->GetQualifiedName().Schema(),
		                                           index_info->GetQualifiedName().Name()));

		auto index_entry = make_uniq<SQLiteIndexEntry>(sqlite_catalog, sqlite_catalog.GetMainSchema(), *index_info,
		                                               std::move(table_name));
		result = std::move(index_entry);
		break;
	}
	default:
		throw InternalException("Unrecognized catalog entry type");
	}
	if (entry && !IsUnreadableView(*result)) {
		// the view can be read now, the views over it are loaded again
		catalog_map->EraseEntry(entry_name);
	}
	return catalog_map->InsertEntry(entry_name, std::move(result));
}

void SQLiteTransaction::ClearTableEntry(const string &table_name) {
	catalog_map->EraseEntry(table_name);
}

void SQLiteTransaction::ClearCatalogCache() {
	catalog_map->Clear();
}

void SQLiteTransaction::ClearRowIdInfo() {
	catalog_map->ClearRowIdInfo();
}

void SQLiteTransaction::ClearRowIdInfo(const string &table_name) {
	catalog_map->ClearRowIdInfo(table_name);
}

string GetDropSQL(CatalogType type, const string &table_name, bool cascade) {
	string result;
	result = "DROP ";
	switch (type) {
	case CatalogType::TABLE_ENTRY:
		result += "TABLE ";
		break;
	case CatalogType::VIEW_ENTRY:
		result += "VIEW ";
		break;
	case CatalogType::INDEX_ENTRY:
		result += "INDEX ";
		break;
	default:
		throw InternalException("Unsupported type for drop");
	}
	result += SQLiteUtils::WriteOptionallyQuoted(table_name);
	return result;
}

void SQLiteTransaction::DropEntry(ClientContext &context, CatalogType type, const string &table_name, bool cascade) {
	catalog_map->EraseEntry(table_name);
	GetDB(context).Execute(GetDropSQL(type, table_name, cascade));
}

} // namespace duckdb
