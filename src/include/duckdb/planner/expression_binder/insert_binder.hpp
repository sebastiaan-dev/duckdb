//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_binder/insert_binder.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {

//! The INSERT binder is responsible for binding expressions within the VALUES of an INSERT statement
class InsertBinder : public ExpressionBinder {
public:
	InsertBinder(Binder &binder, ClientContext &context);

	//! Binds a value of the target type. In a PREPARE, a call such as now() becomes an evaluated parameter
	unique_ptr<Expression> BindValue(const ParsedExpression &value);

protected:
	BindResult BindExpression(const ParsedExpression &expr, idx_t depth, bool root_expression = false) override;

	string UnsupportedAggregateMessage() override;

private:
	//! The calls that were replaced by parameters
	vector<pair<const_reference<ParsedExpression>, unique_ptr<Expression>>> evaluated_calls;
};

} // namespace duckdb
