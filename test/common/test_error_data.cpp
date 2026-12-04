#include "catch.hpp"
#include "test_exception_matcher.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/binder_exception.hpp"

using namespace duckdb;

namespace {

struct ForeignError : public std::runtime_error {
	using std::runtime_error::runtime_error;
};

template <class EXCEPTION>
ErrorData CaughtError(EXCEPTION exception) {
	try {
		throw exception;
	} catch (const std::exception &ex) {
		return ErrorData(ex);
	}
}

ErrorData ThrownAgain(const ErrorData &error) {
	try {
		error.Throw();
	} catch (const std::exception &ex) {
		return ErrorData(ex);
	}
}

} // namespace

TEST_CASE("An error is thrown again as the exception it was made from", "[error_data]") {
	REQUIRE_THROWS_MATCHES(CaughtError(BinderException("no such column")).Throw(), std::exception,
	                       ExceptionMatches(ExceptionType::BINDER, Catch::Equals("no such column")));
	REQUIRE_THROWS_AS(CaughtError(ForeignError("from a library")).Throw(), ForeignError);

	const auto prefixed = [] {
		try {
			CaughtError(BinderException("no such column")).Throw("while binding: ");
		} catch (const std::exception &ex) {
			return ErrorData(ex);
		}
	}();
	REQUIRE(prefixed.Type() == ExceptionType::BINDER);
	REQUIRE(prefixed.RawMessage() == "while binding: no such column");
}

TEST_CASE("An error that is thrown again has what was added to it", "[error_data]") {
	auto error = CaughtError(BinderException("no such column"));
	error.AddQueryLocation(QueryLocation(7, 3));
	error.SetExtraInfo("hint", "look at the table");
	const auto thrown = ThrownAgain(error);
	REQUIRE(thrown.Type() == ExceptionType::BINDER);
	REQUIRE(thrown.RawMessage() == "no such column");
	REQUIRE(thrown.ExtraInfo().at("position") == "7");
	REQUIRE(thrown.ExtraInfo().at("hint") == "look at the table");

	auto merged = CaughtError(InvalidInputException("bad value"));
	merged.Merge(ErrorData(ExceptionType::FATAL, "the disk is gone"));
	REQUIRE(ThrownAgain(merged).Type() == ExceptionType::FATAL);

	auto foreign = CaughtError(ForeignError("from a library"));
	foreign.AddQueryLocation(QueryLocation(7, 3));
	REQUIRE_THROWS_AS(foreign.Throw(), ForeignError);
}

TEST_CASE("An error made while another one is handled stays its own", "[error_data]") {
	try {
		throw InvalidInputException("handled");
	} catch (const std::exception &) {
		const ErrorData error(BinderException("raised by the handler"));
		const auto thrown = ThrownAgain(error);
		REQUIRE(thrown.Type() == ExceptionType::BINDER);
		REQUIRE(thrown.RawMessage() == "raised by the handler");
	}
}
