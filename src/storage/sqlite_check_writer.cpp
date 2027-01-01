#include "storage/sqlite_check_writer.hpp"

#include "duckdb/common/operator/add.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/check_binder.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "sqlite_sql_writer.hpp"
#include "sqlite_utils.hpp"

namespace duckdb {

class SQLiteCheckWriter {
public:
	SQLiteCheckWriter(ClientContext &context, const CreateTableInfo &info, const Constraint &constraint)
	    : context(context), info(info), constraint(constraint) {
	}

	string Write() {
		// DuckDB reads the table with the column types of SQLite
		ColumnList columns;
		for (auto &column : info.columns.Logical()) {
			auto sqlite_column = column.Copy();
			if (!column.Generated()) {
				sqlite_column.SetType(SQLiteUtils::ToSQLiteType(column.GetType()));
				column_names.push_back(column.Name().GetIdentifierName());
			}
			columns.AddColumn(std::move(sqlite_column));
		}
		auto &expression = *constraint.Cast<CheckConstraint>().expression;
		auto binder = Binder::CreateBinder(context);
		unique_ptr<Expression> bound;
		try {
			physical_index_set_t bound_columns;
			CheckBinder check_binder(*binder, context, info.GetTableName(), columns, bound_columns);
			bound = check_binder.Bind(expression);
		} catch (std::exception &ex) {
			// the statement has bound the constraint with its own types
			vector<string> stored_columns;
			AddStoredColumns(expression, stored_columns);
			Unsupported("the table stores " + StringUtil::Join(stored_columns, ", ") + ": " +
			            StringUtil::Split(ErrorData(ex).RawMessage(), '\n')[0]);
		}
		if (binder->GetStatementProperties().always_require_rebind) {
			// DuckDB computes such a value again for every statement
			Unsupported("a value that changes with the statement, like the current time");
		}
		vector<string> parts;
		if (bound->GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
			for (auto &child : bound->Cast<BoundConjunctionExpression>().GetChildren()) {
				parts.push_back(WriteExpression(*child));
			}
		} else {
			parts.push_back(WriteExpression(*bound));
		}
		parts.insert(parts.end(), conditions.begin(), conditions.end());
		return "CHECK(" + (parts.size() == 1 ? parts[0] : "(" + StringUtil::Join(parts, " AND ") + ")") + ")";
	}

private:
	[[noreturn]] void Unsupported(const string &reason) {
		throw BinderException("SQLite tables do not support the constraint %s - %s", constraint.ToString(), reason);
	}

	//! The columns that the table stores with another type
	void AddStoredColumns(const ParsedExpression &expr, vector<string> &stored_columns) {
		if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
			for (auto &name : expr.Cast<ColumnRefExpression>().ColumnNames()) {
				if (!info.columns.ColumnExists(name)) {
					continue;
				}
				auto &type = info.columns.GetColumn(name).Type();
				auto stored = name.GetIdentifierName() + " as " + SQLiteUtils::ToSQLiteType(type).ToString();
				if (SQLiteUtils::ToSQLiteType(type) != type &&
				    std::find(stored_columns.begin(), stored_columns.end(), stored) == stored_columns.end()) {
					stored_columns.push_back(stored);
				}
				break;
			}
		}
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](const ParsedExpression &child) { AddStoredColumns(child, stored_columns); });
	}

	static bool IsInteger(const LogicalType &type) {
		return type.id() != LogicalTypeId::BOOLEAN && SQLiteUtils::ToSQLiteType(type) == LogicalType::BIGINT;
	}

	//! The types whose values SQLite compares as DuckDB does, it stores them as integers or as they are
	static bool IsComparable(const LogicalType &type) {
		auto stored_type = SQLiteUtils::ToSQLiteType(type);
		return stored_type == LogicalType::BIGINT || stored_type == type;
	}

	//! A condition beside the constraint that is false where DuckDB raises an error
	void AddCondition(const string &condition) {
		if (lazy_depth > 0) {
			Unsupported("an operation that can raise an error inside CASE or COALESCE");
		}
		if (condition_set.insert(condition).second) {
			conditions.push_back(condition);
		}
	}

	//! DuckDB raises an error for a result beyond the type, SQLite goes on with a floating point number
	void AddRangeCondition(const string &sql, const LogicalType &type) {
		if (type.id() == LogicalTypeId::BIGINT) {
			AddCondition("(typeof(" + sql + ") <> 'real')");
		} else {
			AddCondition("(" + sql + " BETWEEN " + WriteConstant(Value::MinimumValue(type)) + " AND " +
			             WriteConstant(Value::MaximumValue(type)) + ")");
		}
	}

	//! Functions of SQLite read a string up to its first NUL character
	void AddNulCondition(const string &sql) {
		AddCondition("(instr(" + sql + ", \"char\"(0)) = 0)");
	}

	string WriteConstant(const Value &value) {
		if (value.IsNull()) {
			return "NULL";
		}
		auto &type = value.type();
		if (type.id() == LogicalTypeId::BOOLEAN) {
			return BooleanValue::Get(value) ? "1" : "0";
		}
		if (IsInteger(type)) {
			return value.ToString();
		}
		if (type.id() == LogicalTypeId::DOUBLE) {
			auto number = DoubleValue::Get(value);
			if (std::isnan(number)) {
				Unsupported("SQLite has no NaN");
			}
			bool exact;
			auto literal = SQLiteWriteDouble(number, exact);
			if (std::isinf(number)) {
				return literal;
			}
			if (!exact && std::trunc(number) == number && std::fabs(number) < 9223372036854775808.0) {
				// SQLite converts an integer to the nearest floating point number
				return "CAST(" + to_string(static_cast<int64_t>(number)) + " AS REAL)";
			}
			if (!exact) {
				Unsupported("SQLite does not read the number " + value.ToString() + " as it is");
			}
			// the text of DuckDB does not depend on the locale of the process
			return value.ToString();
		}
		if (type.id() == LogicalTypeId::VARCHAR && StringType::GetCollation(type).empty()) {
			auto &text = StringValue::Get(value);
			if (text.find('\0') != string::npos) {
				Unsupported("a string constant with a NUL character");
			}
			return SQLiteUtils::WriteQuotedAndEscaped(text, '\'');
		}
		Unsupported("SQLite has no constant of the type " + type.ToString());
	}

	bool TryGetConstant(const Expression &expr, Value &value) {
		if (!expr.IsFoldable()) {
			return false;
		}
		if (!ExpressionExecutor::TryEvaluateScalar(context, expr, value)) {
			Unsupported(expr.ToString() + " raises an error for every row");
		}
		return true;
	}

	string WriteCast(const BoundFunctionExpression &cast) {
		auto &child = BoundCastExpression::Child(cast);
		auto &source = child.GetReturnType();
		auto &target = cast.GetReturnType();
		if (BoundCastExpression::IsTryCast(cast)) {
			Unsupported("SQLite has no TRY_CAST");
		}
		auto sql = WriteExpression(child);
		bool source_is_integer = IsInteger(source) || source.id() == LogicalTypeId::BOOLEAN;
		if (source == target || source.id() == LogicalTypeId::SQLNULL) {
			return sql;
		}
		if (target.id() == LogicalTypeId::BOOLEAN && (source_is_integer || source.id() == LogicalTypeId::DOUBLE)) {
			return "(" + sql + " <> 0)";
		}
		if (IsInteger(target) && source_is_integer) {
			if (source.id() != LogicalTypeId::BOOLEAN && target.id() != LogicalTypeId::BIGINT) {
				AddRangeCondition(sql, target);
			}
			return sql;
		}
		if (target.id() == LogicalTypeId::DOUBLE && source_is_integer) {
			return "CAST(" + sql + " AS REAL)";
		}
		Unsupported("SQLite converts " + source.ToString() + " to " + target.ToString() + " by other rules");
	}

	//! The integer that is compared with a DECIMAL or HUGEINT constant
	optional_ptr<const Expression> GetIntegerOfDecimal(const Expression &expr) {
		auto &type = expr.GetReturnType();
		bool is_decimal = type.id() == LogicalTypeId::DECIMAL;
		if ((!is_decimal && type.id() != LogicalTypeId::HUGEINT) || !BoundCastExpression::IsCast(expr)) {
			return nullptr;
		}
		auto &child = BoundCastExpression::Child(expr.Cast<BoundFunctionExpression>());
		// the conversion cannot fail when the type holds every integer of 64 bits
		if (!IsInteger(child.GetReturnType()) ||
		    (is_decimal && DecimalType::GetWidth(type) - DecimalType::GetScale(type) < 19)) {
			return nullptr;
		}
		return &child;
	}

	string WriteComparisonOperator(ExpressionType type) {
		// older versions of SQLite read IS and IS NOT only
		if (type == ExpressionType::COMPARE_DISTINCT_FROM) {
			return "IS NOT";
		}
		if (type == ExpressionType::COMPARE_NOT_DISTINCT_FROM) {
			return "IS";
		}
		return SQLiteComparisonOperator(type);
	}

	//! Writes the comparison of an integer with a DECIMAL constant as one with the integer below or above it
	bool TryWriteDecimalComparison(const Expression &left, const Expression &right, ExpressionType type,
	                               string &result) {
		auto integer = GetIntegerOfDecimal(left);
		bool flipped = !integer;
		if (flipped) {
			integer = GetIntegerOfDecimal(right);
			type = FlipComparisonExpression(type);
		}
		Value constant;
		if (!integer || !TryGetConstant(flipped ? left : right, constant)) {
			return false;
		}
		Value bound(LogicalType::BIGINT);
		if (!constant.IsNull()) {
			auto integer_constant = constant.DefaultTryCastAs(LogicalType::BIGINT);
			if (!integer_constant) {
				return false;
			}
			bound = *integer_constant;
			auto rounded = bound.DefaultCastAs(constant.type());
			if (rounded != constant) {
				// k > 1.5 is k > 1, k >= 1.5 is k >= 2, k < 1.5 is k < 2 and k <= 1.5 is k <= 1
				bool below =
				    type == ExpressionType::COMPARE_GREATERTHAN || type == ExpressionType::COMPARE_LESSTHANOREQUALTO;
				bool above =
				    type == ExpressionType::COMPARE_GREATERTHANOREQUALTO || type == ExpressionType::COMPARE_LESSTHAN;
				if (!below && !above) {
					return false;
				}
				int64_t step = 0;
				if (below && rounded > constant) {
					step = -1;
				} else if (above && rounded < constant) {
					step = 1;
				}
				int64_t number;
				if (!TryAddOperator::Operation(bound.GetValue<int64_t>(), step, number)) {
					// the integer beside the constant is beyond 64 bits
					return false;
				}
				bound = Value::BIGINT(number);
			}
		}
		auto sql = WriteExpression(*integer);
		result = "(" + sql + " " + WriteComparisonOperator(type) + " " + WriteConstant(bound) + ")";
		return true;
	}

	string WriteComparison(const Expression &left, const Expression &right, ExpressionType type) {
		string decimal_comparison;
		if (TryWriteDecimalComparison(left, right, type, decimal_comparison)) {
			return decimal_comparison;
		}
		if (left.GetReturnType() != right.GetReturnType() || !IsComparable(left.GetReturnType())) {
			Unsupported("SQLite compares " + left.GetReturnType().ToString() + " and " +
			            right.GetReturnType().ToString() + " values by other rules");
		}
		auto op = WriteComparisonOperator(type);
		auto left_sql = WriteExpression(left);
		auto right_sql = WriteExpression(right);
		return "(" + left_sql + " " + op + " " + right_sql + ")";
	}

	string WriteBetween(const BoundFunctionExpression &between) {
		auto &input = BoundBetweenExpression::Input(between);
		auto &lower_bound = BoundBetweenExpression::LowerBound(between);
		auto &upper_bound = BoundBetweenExpression::UpperBound(between);
		auto &type = input.GetReturnType();
		if (BoundBetweenExpression::LowerInclusive(between) && BoundBetweenExpression::UpperInclusive(between) &&
		    IsComparable(type) && lower_bound.GetReturnType() == type && upper_bound.GetReturnType() == type) {
			auto value = WriteExpression(input);
			auto low = WriteExpression(lower_bound);
			auto high = WriteExpression(upper_bound);
			return "(" + value + " BETWEEN " + low + " AND " + high + ")";
		}
		auto lower = WriteComparison(input, lower_bound, BoundBetweenExpression::LowerComparisonType(between));
		auto upper = WriteComparison(input, upper_bound, BoundBetweenExpression::UpperComparisonType(between));
		return "(" + lower + " AND " + upper + ")";
	}

	//! DuckDB evaluates the branch that a row takes only
	string WriteLazy(const std::function<string()> &write) {
		lazy_depth++;
		auto sql = write();
		lazy_depth--;
		return sql;
	}

	string WriteOperator(const BoundOperatorExpression &op) {
		auto &children = op.GetChildren();
		switch (op.GetExpressionType()) {
		case ExpressionType::OPERATOR_NOT:
			return "(NOT " + WriteExpression(*children[0]) + ")";
		case ExpressionType::OPERATOR_IS_NULL:
			return "(" + WriteExpression(*children[0]) + " IS NULL)";
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return "(" + WriteExpression(*children[0]) + " IS NOT NULL)";
		case ExpressionType::COMPARE_IN: {
			if (!IsComparable(children[0]->GetReturnType())) {
				Unsupported("SQLite compares " + children[0]->GetReturnType().ToString() + " values by other rules");
			}
			auto value = WriteExpression(*children[0]);
			vector<string> values;
			for (idx_t i = 1; i < children.size(); i++) {
				if (children[i]->GetReturnType() != children[0]->GetReturnType()) {
					Unsupported("SQLite compares the values of the IN list by other rules");
				}
				values.push_back(WriteExpression(*children[i]));
			}
			return "(" + value + " IN (" + StringUtil::Join(values, ", ") + "))";
		}
		case ExpressionType::OPERATOR_COALESCE:
			return WriteLazy([&]() {
				vector<string> values;
				for (auto &child : children) {
					values.push_back(WriteExpression(*child));
				}
				return values.size() == 1 ? values[0] : "coalesce(" + StringUtil::Join(values, ", ") + ")";
			});
		default:
			Unsupported("SQLite has no " + ExpressionTypeToString(op.GetExpressionType()));
		}
	}

	string WriteCase(const BoundCaseExpression &case_expr) {
		if (case_expr.Operand()) {
			Unsupported("a CASE with an operand");
		}
		return WriteLazy([&]() {
			string sql = "CASE";
			for (auto &check : case_expr.CaseChecks()) {
				sql += " WHEN " + WriteExpression(*check.when_expr);
				sql += " THEN " + WriteExpression(*check.then_expr);
			}
			return sql + " ELSE " + WriteExpression(case_expr.Else()) + " END";
		});
	}

	//! SQLite's LIKE ignores the case of ASCII letters, a LIKE or GLOB of a column is written as a GLOB
	string WriteLike(const BoundFunctionExpression &func, const string &name) {
		auto &children = func.GetChildren();
		Value pattern;
		Value escape;
		for (idx_t i = 1; i < children.size(); i++) {
			auto &value = i == 1 ? pattern : escape;
			if (!TryGetConstant(*children[i], value) || value.IsNull() || value.type().id() != LogicalTypeId::VARCHAR) {
				Unsupported("the pattern is not a constant string");
			}
		}
		auto &pattern_str = StringValue::Get(pattern);
		string escape_str = children.size() > 2 ? StringValue::Get(escape) : string();
		string glob_pattern;
		if (name == "~~~") {
			// as the remote pushdown, classes and escapes differ
			if (pattern_str.find_first_of("[]\\?") != string::npos) {
				Unsupported("SQLite matches the pattern differently");
			}
			glob_pattern = pattern_str;
		} else if (escape_str.size() > 1 ||
		           !SQLiteLikeToGlob(pattern_str, !escape_str.empty(), escape_str.empty() ? '\0' : escape_str[0],
		                             glob_pattern)) {
			Unsupported("SQLite matches the pattern differently");
		}
		if (children[0]->GetExpressionClass() != ExpressionClass::BOUND_REF ||
		    children[0]->GetReturnType() != LogicalType::VARCHAR) {
			// GLOB knows no collation and SQLite computes an expression by its own rules
			Unsupported("the string must be a column without a collation");
		}
		auto column = WriteExpression(*children[0]);
		AddNulCondition(column);
		bool negated = name[0] == '!' || StringUtil::StartsWith(name, "not_");
		return "(" + column + (negated ? " NOT GLOB " : " GLOB ") + WriteConstant(Value(glob_pattern)) + ")";
	}

	//! The constant that a row is divided by, SQLite yields NULL for a zero divisor
	string WriteDivisor(const Expression &divisor, bool integer_division) {
		Value value;
		if (!TryGetConstant(divisor, value) || value.IsNull()) {
			Unsupported("the divisor is not a constant");
		}
		if (integer_division) {
			auto number = value.GetValue<int64_t>();
			if (number == 0 || number == -1) {
				Unsupported("the divisor is 0 or -1");
			}
		} else if (value.GetValue<double>() == 0 || !std::isfinite(value.GetValue<double>())) {
			// a NaN arises from zero or infinite numbers on both sides
			Unsupported("the divisor is 0 or not finite");
		}
		return WriteConstant(value);
	}

	//! A floating point constant that gives no NaN with any number, for a product it is not zero either
	bool IsFiniteConstant(const Expression &expr, bool nonzero) {
		Value value;
		if (!TryGetConstant(expr, value) || value.IsNull()) {
			return false;
		}
		auto number = value.GetValue<double>();
		return std::isfinite(number) && (!nonzero || number != 0);
	}

	string WriteArithmetic(const BoundFunctionExpression &func, const string &name) {
		auto &children = func.GetChildren();
		auto &type = func.GetReturnType();
		bool integers = IsInteger(type);
		for (auto &child : children) {
			integers = integers && IsInteger(child->GetReturnType());
		}
		bool doubles = type.id() == LogicalTypeId::DOUBLE;
		for (auto &child : children) {
			doubles = doubles && child->GetReturnType().id() == LogicalTypeId::DOUBLE;
		}
		if (!integers && !doubles) {
			Unsupported("SQLite computes " + name + " of " + children[0]->GetReturnType().ToString() +
			            " values by other rules");
		}
		if (children.size() == 1) {
			if (name == "+") {
				return WriteExpression(*children[0]);
			}
			auto sql = "(-" + WriteExpression(*children[0]) + ")";
			if (integers) {
				AddRangeCondition(sql, type);
			}
			return sql;
		}
		auto left = WriteExpression(*children[0]);
		if (name == "/" || name == "//" || name == "%") {
			if (doubles != (name == "/")) {
				Unsupported("SQLite computes " + name + " of " + type.ToString() + " values by other rules");
			}
			auto divisor = WriteDivisor(*children[1], integers);
			return "(" + left + (name == "%" ? " % " : " / ") + divisor + ")";
		}
		auto right = WriteExpression(*children[1]);
		auto sql = "(" + left + " " + name + " " + right + ")";
		if (integers) {
			AddRangeCondition(sql, type);
		} else if (!IsFiniteConstant(*children[0], name == "*") && !IsFiniteConstant(*children[1], name == "*")) {
			// SQLite has no NaN, a row with one is refused
			AddCondition("(" + sql + " IS NOT NULL OR " + left + " IS NULL OR " + right + " IS NULL)");
		}
		return sql;
	}

	string WriteFunction(const BoundFunctionExpression &func) {
		static const case_insensitive_set_t LIKE_FUNCTIONS = {"~~", "!~~", "~~~", "like_escape", "not_like_escape"};
		static const case_insensitive_set_t ILIKE_FUNCTIONS = {"~~*", "!~~*", "ilike_escape", "not_ilike_escape"};
		static const case_insensitive_set_t ARITHMETIC = {"+", "-", "*", "/", "//", "%"};
		static const case_insensitive_set_t SQLITE_OPERATORS = {"+", "-", "*",  "/",  "%", "||",
		                                                        "&", "|", "<<", ">>", "~", "->>"};
		auto name = StringUtil::Lower(func.Function().GetName().GetIdentifierName());
		auto &children = func.GetChildren();
		if (LIKE_FUNCTIONS.count(name) > 0) {
			return WriteLike(func, name);
		}
		if (ILIKE_FUNCTIONS.count(name) > 0) {
			Unsupported("SQLite has no ILIKE");
		}
		if (ARITHMETIC.count(name) > 0) {
			return WriteArithmetic(func, name);
		}
		if (name == "abs" && (IsInteger(func.GetReturnType()) || func.GetReturnType().id() == LogicalTypeId::DOUBLE)) {
			auto value = WriteExpression(*children[0]);
			auto sql = "abs(" + value + ")";
			if (func.GetReturnType().id() == LogicalTypeId::BIGINT) {
				// SQLite raises the error of the smallest integer only where it evaluates the function
				AddCondition("(" + value + " <> " + WriteConstant(Value::MinimumValue(LogicalType::BIGINT)) + ")");
			} else if (IsInteger(func.GetReturnType())) {
				AddRangeCondition(sql, func.GetReturnType());
			}
			return sql;
		}
		if ((name == "&" || name == "|" || name == "~") && func.GetReturnType() == LogicalType::BIGINT) {
			auto left = WriteExpression(*children[0]);
			if (children.size() == 1) {
				return "(~" + left + ")";
			}
			auto right = WriteExpression(*children[1]);
			return "(" + left + " " + name + " " + right + ")";
		}
		if (name == "||" && func.GetReturnType() == LogicalType::VARCHAR) {
			auto left = WriteExpression(*children[0]);
			auto right = WriteExpression(*children[1]);
			return "(" + left + " || " + right + ")";
		}
		if ((name == "length" || name == "len") && children[0]->GetReturnType() == LogicalType::VARCHAR) {
			auto text = WriteExpression(*children[0]);
			AddNulCondition(text);
			return "length(" + text + ")";
		}
		if (func.IsOperator() && SQLITE_OPERATORS.count(name) == 0) {
			Unsupported("SQLite has no operator " + name);
		}
		Unsupported("SQLite computes " + name + " by other rules or not at all");
	}

	string WriteExpression(const Expression &expr) {
		Value constant;
		if (TryGetConstant(expr, constant)) {
			return WriteConstant(constant);
		}
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::BOUND_REF:
			return SQLiteUtils::WriteOptionallyQuoted(column_names[expr.Cast<BoundReferenceExpression>().Index()]);
		case ExpressionClass::BOUND_CONJUNCTION: {
			vector<string> parts;
			for (auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
				parts.push_back(WriteExpression(*child));
			}
			return "(" +
			       StringUtil::Join(parts,
			                        expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND ? " AND " : " OR ") +
			       ")";
		}
		case ExpressionClass::BOUND_OPERATOR:
			return WriteOperator(expr.Cast<BoundOperatorExpression>());
		case ExpressionClass::BOUND_CASE:
			return WriteCase(expr.Cast<BoundCaseExpression>());
		case ExpressionClass::BOUND_FUNCTION: {
			auto &func = expr.Cast<BoundFunctionExpression>();
			if (BoundCastExpression::IsCast(expr)) {
				return WriteCast(func);
			}
			if (BoundComparisonExpression::IsComparison(expr)) {
				return WriteComparison(BoundComparisonExpression::Left(func), BoundComparisonExpression::Right(func),
				                       expr.GetExpressionType());
			}
			if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
				return WriteBetween(func);
			}
			return WriteFunction(func);
		}
		default:
			Unsupported("SQLite has no form of " + expr.ToString());
		}
	}

private:
	ClientContext &context;
	const CreateTableInfo &info;
	const Constraint &constraint;
	//! The names of the stored columns by their position in a row
	vector<string> column_names;
	vector<string> conditions;
	unordered_set<string> condition_set;
	idx_t lazy_depth = 0;
};

string WriteSQLiteCheckConstraint(ClientContext &context, const CreateTableInfo &info, const Constraint &constraint) {
	return SQLiteCheckWriter(context, info, constraint).Write();
}

} // namespace duckdb
