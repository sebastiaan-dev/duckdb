#include "duckdb/planner/binder.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/algorithm.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_prepare.hpp"

namespace duckdb {

static bool GivesValueAsIs(const Expression &expr) {
	if (BoundCastExpression::IsCast(expr)) {
		// the literal of a DEFAULT can get a cast to its own type
		auto &cast = expr.Cast<BoundFunctionExpression>();
		return BoundCastExpression::SourceType(cast) == BoundCastExpression::TargetType(cast) &&
		       GivesValueAsIs(BoundCastExpression::Child(cast));
	}
	const auto expression_class = expr.GetExpressionClass();
	return expression_class == ExpressionClass::BOUND_PARAMETER ||
	       expression_class == ExpressionClass::BOUND_CONSTANT || expression_class == ExpressionClass::BOUND_COLUMN_REF;
}

static bool PlanOnlyStoresValues(const LogicalOperator &op) {
	bool result =
	    op.type == LogicalOperatorType::LOGICAL_INSERT || op.type == LogicalOperatorType::LOGICAL_PROJECTION ||
	    op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET || op.type == LogicalOperatorType::LOGICAL_DUMMY_SCAN;
	LogicalOperatorVisitor::EnumerateExpressions(
	    op, [&](const unique_ptr<Expression> *expression) { result = result && GivesValueAsIs(**expression); });
	for (auto &child : op.children) {
		result = result && PlanOnlyStoresValues(*child);
	}
	return result;
}

static bool HasPlainValues(const InsertQueryNode &node, const vector<EvaluatedParameter> &evaluated_parameters) {
	vector<const_reference<ParsedExpression>> computed_values;
	if (!node.GetComputedValues(computed_values)) {
		return false;
	}
	return std::all_of(computed_values.begin(), computed_values.end(), [&](const ParsedExpression &value) {
		return std::any_of(evaluated_parameters.begin(), evaluated_parameters.end(),
		                   [&](const EvaluatedParameter &parameter) { return parameter.call->Equals(value); });
	});
}

static optional_idx GetPlainInsertTable(ClientContext &context, const PreparedStatementData &prepared,
                                        const LogicalOperator &plan) {
	auto &statement = *prepared.unbound_statement;
	if (statement.type != StatementType::INSERT_STATEMENT || plan.type != LogicalOperatorType::LOGICAL_INSERT) {
		return optional_idx();
	}
	auto &table = plan.Cast<LogicalInsert>().table;
	auto &node = *statement.Cast<InsertStatement>().node;
	const bool is_plain = HasPlainValues(node, prepared.evaluated_parameters) &&
	                      table.InsertOnlyStoresValues(context) && PlanOnlyStoresValues(plan);
	return is_plain ? table.oid : optional_idx();
}

BoundStatement Binder::Bind(PrepareStatement &stmt) {
	Planner prepared_planner(context);
	vector<EvaluatedParameter> evaluated_parameters;
	prepared_planner.evaluated_parameters = evaluated_parameters;
	auto prepared_data = prepared_planner.PrepareSQLStatement(std::move(stmt.statement));
	prepared_data->evaluated_parameters = std::move(evaluated_parameters);

	if (prepared_planner.properties.always_require_rebind) {
		// we always need to rebind - don't keep the plan around
		prepared_planner.plan.reset();
	}
	return BindPrepare(stmt.name, prepared_planner, std::move(prepared_data));
}

BoundStatement Binder::BindPrepare(const Identifier &name, Planner &prepared_planner,
                                   shared_ptr<PreparedStatementData> prepared_data) {
	global_binder_state->bound_tables = prepared_planner.binder->global_binder_state->bound_tables;

	auto &plan = prepared_planner.plan;
	if (plan && !prepared_data->value_map.empty()) {
		prepared_data->plain_insert_table = GetPlainInsertTable(context, *prepared_data, *plan);
	}
	if (!prepared_data->evaluated_parameters.empty() && !prepared_data->plain_insert_table.IsValid()) {
		prepared_data->properties.always_require_rebind = true;
		plan.reset();
	}

	auto prepare = make_uniq<LogicalPrepare>(name, std::move(prepared_data), std::move(plan));
	// we can always prepare, even if the transaction has been invalidated
	// this is required because most clients ALWAYS invoke prepared statements
	auto &properties = GetStatementProperties();
	// the PREPARE binds the statement, so it must be bound again when a catalog the statement read changes
	for (auto &entry : prepared_planner.properties.read_databases) {
		properties.read_databases.insert(entry);
	}
	properties.requires_valid_transaction = false;
	properties.bound_all_parameters = true;
	properties.parameter_count = 0;
	properties.return_type = StatementReturnType::NOTHING;

	BoundStatement result;
	result.names = {"Success"};
	result.types = {LogicalType::BOOLEAN};
	result.plan = std::move(prepare);
	return result;
}

} // namespace duckdb
