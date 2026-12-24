#include "storage/sqlite_transaction.hpp"
#include "storage/sqlite_catalog.hpp"
#include "storage/sqlite_index_entry.hpp"
#include "storage/sqlite_schema_entry.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "sqlite_stmt.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/common/file_system.hpp"

namespace duckdb {

class SQLiteViewEntry : public ViewCatalogEntry {
public:
	SQLiteViewEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateViewInfo &info, bool evaluated_by_sqlite)
	    : ViewCatalogEntry(catalog, schema, info), evaluated_by_sqlite(evaluated_by_sqlite) {
	}

	const bool evaluated_by_sqlite;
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

static bool ReadsOnlyTextOfSQLiteViews(SQLiteCatalogMap &catalog_map, const CreateViewInfo &info) {
	for (auto &type : info.types) {
		if (type.id() != LogicalTypeId::VARCHAR) {
			return false;
		}
	}
	bool result = true;
	ParsedExpressionIterator::EnumerateQueryNodes(*info.query->node, [&](QueryNode &node) {
		if (!node.cte_map.map.empty()) {
			result = false;
		}
		identifier_set_t names;
		auto visit_ref = [&](TableRef &ref) {
			if (ref.type == TableReferenceType::JOIN) {
				return;
			}
			optional_ptr<CatalogEntry> entry;
			if (ref.type == TableReferenceType::BASE_TABLE) {
				entry = catalog_map.GetEntry(ref.Cast<BaseTableRef>().Table().GetIdentifierName());
			}
			if (!entry || entry->type != CatalogType::VIEW_ENTRY ||
			    !entry->Cast<SQLiteViewEntry>().evaluated_by_sqlite) {
				result = false;
				return;
			}
			auto columns = entry->Cast<SQLiteViewEntry>().GetColumnInfo();
			names.insert(columns->names.begin(), columns->names.end());
		};
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [](unique_ptr<ParsedExpression> &) {}, visit_ref);
		if (node.type != QueryNodeType::SELECT_NODE) {
			return;
		}
		// SQLite reads a name in double quotes that it cannot find as a string
		auto check_names = [&](unique_ptr<ParsedExpression> &expr) {
			ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(
			    *expr, [&](const ColumnRefExpression &column) {
				    if (!column.IsQualified() && names.count(column.GetColumnName()) == 0) {
					    result = false;
				    }
			    });
		};
		auto &select_list = node.Cast<SelectNode>().select_list;
		for (auto &expr : select_list) {
			check_names(expr);
		}
		for (auto &expr : select_list) {
			names.insert(expr->GetAlias());
		}
		ParsedExpressionIterator::EnumerateQueryNodeChildren(node, check_names, [](TableRef &) {});
	});
	return result;
}

optional_ptr<CatalogEntry> SQLiteTransaction::GetCatalogEntry(ClientContext &context, const string &entry_name) {
	auto entry = catalog_map->GetEntry(entry_name);
	if (entry) {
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
			// only the SQL that remote pushdown generates depends on these - the indexes are read when it needs them
			table->binary_collation = GetDB(context).GetBinaryCollation(entry_name, table->GetColumns());
			table->real_affinity = GetDB(context).GetRealAffinity(entry_name, table->GetColumns());
			table->has_pushdown_info = true;
		}
		result = std::move(table);
		break;
	}
	case CatalogType::VIEW_ENTRY: {
		auto &sqlite_db = GetDB(context);
		string sql;
		sqlite_db.GetViewInfo(entry_name, sql);

		unique_ptr<CreateViewInfo> view_info;
		try {
			view_info = CreateViewInfo::FromCreateView(context, sqlite_catalog.GetMainSchema(), sql);
		} catch (std::exception &) {
			// DuckDB cannot bind the view, so SQLite evaluates it
		}
		auto view_sql = "SELECT * FROM main." + SQLiteUtils::WriteOptionallyQuoted(entry_name);
		SQLiteStatement stmt;
		// SQLite also evaluates a view over such views because DuckDB would compare its numbers as text
		auto evaluated_by_sqlite = !view_info || (ReadsOnlyTextOfSQLiteViews(*catalog_map, *view_info) &&
		                                          sqlite_catalog.SupportsStatementQuery(*view_info->query->node) &&
		                                          sqlite_db.TryPrepare(view_sql, stmt));
		if (evaluated_by_sqlite) {
			auto view_def =
			    StringUtil::Format("CREATE VIEW %s AS FROM sqlite_query(%s, %s)", SQLIdentifier(entry_name),
			                       SQLString(sqlite_catalog.GetName().GetIdentifierName()), SQLString(view_sql));
			view_info = CreateViewInfo::FromCreateView(context, sqlite_catalog.GetMainSchema(), view_def);
		}
		view_info->internal = false;
		result =
		    make_uniq<SQLiteViewEntry>(sqlite_catalog, sqlite_catalog.GetMainSchema(), *view_info, evaluated_by_sqlite);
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
