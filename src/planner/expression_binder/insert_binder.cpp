#include "duckdb/planner/expression_binder/insert_binder.hpp"

#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/expression/bound_default_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"

namespace duckdb {

InsertBinder::InsertBinder(Binder &binder, ClientContext &context) : ExpressionBinder(binder, context) {
}

unique_ptr<Expression> InsertBinder::BindValue(const ParsedExpression &value) {
	auto parameters = binder.GetParameters();
	if (!parameters || !parameters->evaluated_parameters || !target_type.IsValid()) {
		return Bind(value);
	}
	for (auto &entry : evaluated_calls) {
		if (entry.second->GetReturnType() == target_type && entry.first.get().Equals(value)) {
			return entry.second->Copy();
		}
	}
	auto &properties = binder.GetStatementProperties();
	const auto statement_requires_rebind = properties.always_require_rebind;
	auto result = Bind(value);
	if (!BoundFunctionExpression::HasOneValuePerQuery(*result)) {
		return result;
	}
	// only the call is bound again at every EXECUTE
	properties.always_require_rebind = statement_requires_rebind;
	const auto name = value.ToString();
	Identifier identifier(name);
	for (idx_t i = 2; binder.StatementHasParameter(identifier) || parameters->GetParameters().count(identifier); i++) {
		identifier = Identifier(name + " " + to_string(i));
	}
	auto parameter = parameters->AddEvaluatedParameter(identifier, value, target_type);
	evaluated_calls.emplace_back(value, parameter->Copy());
	return std::move(parameter);
}

BindResult InsertBinder::BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::DEFAULT:
		return BindResult(BinderException::Unsupported(expr, "DEFAULT is not allowed here!"));
	case ExpressionClass::WINDOW:
		return BindResult(BinderException::Unsupported(expr, "INSERT statement cannot contain window functions!"));
	default:
		return ExpressionBinder::BindExpression(expr, depth);
	}
}

string InsertBinder::UnsupportedAggregateMessage() {
	return "INSERT statement cannot contain aggregates!";
}

} // namespace duckdb
