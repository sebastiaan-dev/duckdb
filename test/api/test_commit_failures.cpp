#include "catch.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "test_helpers.hpp"

#include <functional>
#include <future>
#include <thread>

using namespace duckdb;

namespace {

struct FailurePoint {
	void Arm(idx_t fail_at, idx_t failure_count) {
		remaining = fail_at - 1;
		remaining_failures = failure_count;
		failed = false;
		armed = true;
	}
	bool Disarm() {
		armed = false;
		return failed;
	}
	bool Fails() {
		if (!armed) {
			return false;
		}
		if (remaining > 0) {
			remaining--;
			return false;
		}
		if (remaining_failures == 0) {
			return false;
		}
		remaining_failures--;
		failed = true;
		return true;
	}

	atomic<bool> armed {false};
	atomic<bool> failed {false};
	atomic<idx_t> remaining {0};
	atomic<idx_t> remaining_failures {0};
};

struct FailingAllocatorData : public PrivateAllocatorData {
	explicit FailingAllocatorData(FailurePoint &failure_p) : failure(failure_p) {
	}

	FailurePoint &failure;
};

data_ptr_t FailingAllocate(PrivateAllocatorData *private_data, idx_t size) {
	auto &failure = static_cast<FailingAllocatorData *>(private_data)->failure;
	return failure.Fails() ? nullptr : Allocator::DefaultAllocate(nullptr, size);
}

void FailingFree(PrivateAllocatorData *, data_ptr_t pointer, idx_t size) {
	Allocator::DefaultFree(nullptr, pointer, size);
}

data_ptr_t FailingReallocate(PrivateAllocatorData *private_data, data_ptr_t pointer, idx_t old_size, idx_t size) {
	auto &failure = static_cast<FailingAllocatorData *>(private_data)->failure;
	return failure.Fails() ? nullptr : Allocator::DefaultReallocate(nullptr, pointer, old_size, size);
}

class FailingFileSystem : public LocalFileSystem {
public:
	FailingFileSystem(FailurePoint &failure_p, string path_part_p)
	    : failure(failure_p), path_part(std::move(path_part_p)) {
	}

	void Read(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		CheckFailure(handle);
		LocalFileSystem::Read(handle, buffer, nr_bytes, location);
	}
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		CheckFailure(handle);
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}

private:
	void CheckFailure(FileHandle &handle) {
		if (StringUtil::Contains(handle.GetPath(), path_part) && failure.Fails()) {
			throw IOException("Injected failure of an access to " + handle.GetPath());
		}
	}

private:
	FailurePoint &failure;
	const string path_part;
};

using configure_t = std::function<void(DBConfig &)>;

void VerifyTables(Connection &con, bool committed) {
	const auto count = Value::BIGINT(committed ? 1001 : 1);
	auto result = con.Query("SELECT (SELECT count(*) FROM a), (SELECT count(*) FROM b), "
	                        "(SELECT sum(length(s)) FROM a) = (SELECT sum(length(s)) FROM b)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(result, 0, {count}));
	REQUIRE(CHECK_COLUMN(result, 1, {count}));
	REQUIRE(CHECK_COLUMN(result, 2, {Value::BOOLEAN(true)}));
	auto insert = con.Query("INSERT INTO a SELECT i, 'again' FROM range(1, 1001) r(i)");
	REQUIRE(insert->HasError() == committed);
	REQUIRE_NO_FAIL(con.Query("DELETE FROM a WHERE s = 'again'"));
}

struct CommitResult {
	bool reached_failure;
	bool committed;
	bool invalidated;
};

CommitResult FailCommit(const configure_t &configure, const string &path, FailurePoint &failure, idx_t fail_at,
                        idx_t failure_count) {
	CommitResult result;
	if (!path.empty()) {
		DeleteDatabase(path);
	}
	{
		DBConfig config;
		configure(config);
		DuckDB db(path.empty() ? nullptr : path.c_str(), &config);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("PRAGMA disable_checkpoint_on_shutdown"));
		REQUIRE_NO_FAIL(con.Query("SET threads = 1"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE a (i BIGINT PRIMARY KEY, s VARCHAR)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE b (s VARCHAR, i BIGINT)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO a VALUES (0, 'first')"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO b VALUES ('first', 0)"));
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO a SELECT i, 'not an inlined string ' || i FROM range(1, 1001) r(i)"));
		REQUIRE_NO_FAIL(con.Query("INSERT INTO b SELECT s, i FROM a WHERE i > 0"));

		failure.Arm(fail_at, failure_count);
		auto commit = con.Query("COMMIT");
		result.reached_failure = failure.Disarm();
		result.committed = !commit->HasError();

		if (commit->HasError() && con.HasActiveTransaction()) {
			REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		}
		result.invalidated = con.Query("SELECT i FROM a LIMIT 1")->HasError();
		if (!result.invalidated) {
			VerifyTables(con, result.committed);
		}
	}
	if (!path.empty()) {
		DuckDB db(path);
		Connection con(db);
		VerifyTables(con, result.committed);
	}
	return result;
}

} // namespace

TEST_CASE("A commit that runs out of memory at any allocation leaves nothing behind", "[api][transaction]") {
#ifdef DUCKDB_DEBUG_DESTROY_BLOCKS
	// this build also allocates when a block is unpinned
	return;
#endif
	FailurePoint failure;
	auto configure = [&](DBConfig &config) {
		config.allocator = make_uniq<Allocator>(FailingAllocate, FailingFree, FailingReallocate,
		                                        make_uniq<FailingAllocatorData>(failure));
		config.options.enable_block_allocator = false;
	};
	auto count_failed_commits = [&](const string &path) {
		idx_t failed_commits = 0;
		for (idx_t fail_at = 1;; fail_at++) {
			auto result = FailCommit(configure, path, failure, fail_at, NumericLimits<idx_t>::Maximum());
			if (!result.reached_failure) {
				REQUIRE(result.committed);
				return failed_commits;
			}
			failed_commits += !result.committed;
		}
	};
	REQUIRE(count_failed_commits("") > 0);
	REQUIRE(count_failed_commits(TestCreatePath("commit_failures_memory.db")) > 0);
}

TEST_CASE("A commit whose write to the WAL fails leaves nothing behind", "[api][transaction]") {
	FailurePoint failure;
	auto configure = [&](DBConfig &config) {
		config.file_system = make_uniq<VirtualFileSystem>(make_uniq<FailingFileSystem>(failure, ".wal"));
	};
	idx_t fail_at = 1;
	while (true) {
		auto result = FailCommit(configure, TestCreatePath("commit_failures_wal.db"), failure, fail_at,
		                         NumericLimits<idx_t>::Maximum());
		if (!result.reached_failure) {
			REQUIRE(result.committed);
			break;
		}
		REQUIRE(!result.committed);
		REQUIRE(!result.invalidated);
		fail_at++;
	}
	REQUIRE(fail_at > 1);
}

TEST_CASE("A commit that cannot read its rows for the copy appends them without it", "[api][transaction]") {
	FailurePoint failure;
	auto path = TestCreatePath("commit_failures_copy.db");
	DeleteDatabase(path);
	DBConfig config;
	config.file_system = make_uniq<VirtualFileSystem>(make_uniq<FailingFileSystem>(failure, "duckdb_temp"));
	DuckDB db(path, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads = 1"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '10MB'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (i BIGINT, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (-1, 'first')"));
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t SELECT i, repeat('x', 150) FROM range(2000) r(i)"));
	Connection other(db);
	REQUIRE_NO_FAIL(other.Query("CREATE TEMPORARY TABLE big AS SELECT repeat('x', 1000) FROM range(20000)"));

	failure.Arm(1, 1);
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	REQUIRE(failure.Disarm());
	auto result = con.Query("SELECT count(*), sum(length(s)) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(2001)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(5 + 2000 * 150)}));
}

namespace {

void CommitTogether(idx_t connection_count, idx_t row_count, idx_t string_length, const string &memory_limit) {
	auto path = TestCreatePath("commit_together.db");
	DeleteDatabase(path);
	DuckDB db(path);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads = 1"));
	REQUIRE_NO_FAIL(con.Query("SET checkpoint_threshold = '1TB'"));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit = '" + memory_limit + "'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (i BIGINT, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t VALUES (-1, 'first')"));
	vector<unique_ptr<Connection>> connections;
	vector<unique_ptr<PreparedStatement>> commits;
	for (idx_t i = 0; i < connection_count; i++) {
		connections.push_back(make_uniq<Connection>(db));
		REQUIRE_NO_FAIL(connections.back()->Query("BEGIN"));
		REQUIRE_NO_FAIL(connections.back()->Query("INSERT INTO t SELECT i, repeat('x', " + to_string(string_length) +
		                                          ") FROM range(" + to_string(row_count) + ") r(i)"));
		commits.push_back(connections.back()->Prepare("COMMIT"));
		REQUIRE(!commits.back()->HasError());
	}
	std::promise<void> start;
	auto started = start.get_future().share();
	mutex error_lock;
	string first_error;
	vector<std::thread> threads;
	for (auto &commit : commits) {
		threads.emplace_back([&]() {
			started.wait();
			auto result = commit->Execute();
			lock_guard<mutex> guard(error_lock);
			if (result->HasError() && first_error.empty()) {
				first_error = result->GetError();
			}
		});
	}
	start.set_value();
	for (auto &thread : threads) {
		thread.join();
	}
	REQUIRE(first_error == "");
	auto result = con.Query("SELECT count(*), sum(length(s)) FROM t");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(1 + connection_count * row_count)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::HUGEINT(5 + connection_count * row_count * string_length)}));
}

} // namespace

TEST_CASE("Commits that wait for each other do not load their long strings", "[api][transaction]") {
	CommitTogether(32, 500, 20000, "100MB");
}

TEST_CASE("Commits that wait for each other do not pin the blocks of their rows", "[api][transaction][.]") {
	for (idx_t round = 0; round < 3; round++) {
		CommitTogether(200, 2000, 150, "25MB");
	}
}
