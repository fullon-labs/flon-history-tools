// copyright defined in LICENSE.txt
#include "fork_rollback.hpp"

#include <pqxx/pqxx>
#include <pqxx/tablewriter>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

void seed(pqxx::connection& db) {
    pqxx::work t(db);
    t.exec("TRUNCATE fork_rollback_test.rows, fork_rollback_test.fill_status");
    t.exec("INSERT INTO fork_rollback_test.rows VALUES (10,'common'),(11,'old'),(12,'old')");
    t.exec("INSERT INTO fork_rollback_test.fill_status VALUES (12)");
    t.commit();
}

void rewind(pqxx::work&, pqxx::pipeline& pipeline) {
    pipeline.insert("DELETE FROM fork_rollback_test.rows WHERE block_num>=11");
    pipeline.insert("UPDATE fork_rollback_test.fill_status SET head=10");
}

void copy_replacement(pqxx::connection& writer) {
    pqxx::work t(writer);
    t.exec("SET LOCAL lock_timeout='300ms'");
    pqxx::tablewriter copy(t, "fork_rollback_test.rows");
    copy.write_raw_line("11\tnew");
    copy.complete();
    t.commit();
}

int head(pqxx::connection& db) {
    pqxx::work t(db);
    return t.exec("SELECT head FROM fork_rollback_test.fill_status")[0][0].as<int>();
}

void run(pqxx::connection& db, pqxx::connection& writer) {
    // Reproduce the old ordering with a real second PostgreSQL connection.
    // PostgreSQL cannot detect this application-level cycle as a deadlock.
    seed(db);
    {
        pqxx::work rollback(db);
        rollback.exec("DELETE FROM fork_rollback_test.rows WHERE block_num>=11");
        bool blocked = false;
        try {
            copy_replacement(writer);
        } catch (const pqxx::sql_error& e) {
            blocked = e.sqlstate() == "55P03"; // lock_timeout / lock_not_available
        }
        require(blocked, "old uncommitted rollback did not reproduce the COPY lock wait");
    }
    require(head(db) == 12, "failed old rollback changed the checkpoint");

    // Production rollback helper must release row locks before COPY begins.
    state_history::pg::commit_fork_rollback<pqxx::work, pqxx::pipeline>(db, rewind);
    require(head(writer) == 10, "rewound checkpoint is not visible to a new connection");
    copy_replacement(writer);
    {
        pqxx::work t(db);
        const auto rows = t.exec("SELECT block_num,payload FROM fork_rollback_test.rows ORDER BY block_num");
        require(rows.size() == 2 && rows[0][0].as<int>() == 10 && rows[1][1].as<std::string>() == "new",
                "replacement did not preserve the common prefix and replace the old branch");
        // A crash before publishing replacement progress must leave head=10.
        require(head(writer) == 10, "replacement COPY advanced checkpoint prematurely");
    }

    // Reconnect cleanup of a partially copied replacement, then replay it.
    state_history::pg::commit_fork_rollback<pqxx::work, pqxx::pipeline>(db, rewind);
    copy_replacement(writer);
    {
        pqxx::work t(db);
        t.exec("UPDATE fork_rollback_test.fill_status SET head=11");
        t.commit();
    }
    require(head(writer) == 11, "replacement checkpoint was not published");

    // A previous-block mismatch or SQL error must roll back both the deletes
    // and checkpoint update, so reconnect still sees the original branch.
    seed(db);
    bool failed = false;
    try {
        state_history::pg::commit_fork_rollback<pqxx::work, pqxx::pipeline>(db,
            [](auto& t, auto& pipeline) {
                rewind(t, pipeline);
                pipeline.complete();
                while (!pipeline.empty()) pipeline.retrieve();
                throw std::runtime_error("previous block mismatch");
            });
    } catch (const std::runtime_error&) {
        failed = true;
    }
    require(failed && head(writer) == 12, "invalid fork changed the committed checkpoint");
    {
        pqxx::work t(writer);
        require(t.exec("SELECT count(*) FROM fork_rollback_test.rows")[0][0].as<int>() == 3,
                "invalid fork deleted committed rows");
    }

    bool sql_failed = false;
    try {
        state_history::pg::commit_fork_rollback<pqxx::work, pqxx::pipeline>(db,
            [](auto& t, auto& pipeline) {
                rewind(t, pipeline);
                pipeline.insert("SELECT * FROM fork_rollback_test.missing_table");
            });
    } catch (const pqxx::sql_error& e) {
        sql_failed = e.sqlstate() == "42P01";
    }
    require(sql_failed && head(writer) == 12, "SQL failure published a partial rollback");
    std::cout << "fork rollback: reproduced old COPY lock, replacement, reconnect replay and failed rollback passed\n";
}
} // namespace

int main() {
    if (!std::getenv("HISTORY_TEST_POSTGRES")) {
        std::cout << "SKIP: set HISTORY_TEST_POSTGRES=1 and PG* for database history_tools_fork_test\n";
        return 77;
    }
    try {
        pqxx::connection db, writer;
        {
            pqxx::work t(db);
            require(t.exec("SELECT current_database()")[0][0].as<std::string>() == "history_tools_fork_test",
                    "test refuses to run outside database history_tools_fork_test");
            t.exec("CREATE SCHEMA fork_rollback_test");
            t.exec("CREATE TABLE fork_rollback_test.rows(block_num bigint PRIMARY KEY,payload text NOT NULL)");
            t.exec("CREATE TABLE fork_rollback_test.fill_status(head bigint NOT NULL)");
            t.commit();
        }
        try {
            run(db, writer);
        } catch (...) {
            pqxx::work cleanup(db);
            cleanup.exec("DROP SCHEMA fork_rollback_test CASCADE");
            cleanup.commit();
            throw;
        }
        pqxx::work cleanup(db);
        cleanup.exec("DROP SCHEMA fork_rollback_test CASCADE");
        cleanup.commit();
    } catch (const std::exception& e) {
        // Connection exceptions can include connection details. Keep test logs
        // free of credentials; PostgreSQL error codes are checked above.
        std::cerr << "PostgreSQL fork rollback regression failed\n";
        return 1;
    }
}
