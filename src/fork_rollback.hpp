// copyright defined in LICENSE.txt
#pragma once

#include <utility>

namespace state_history::pg {

// Fork deletes and the checkpoint rewind must commit before replacement rows
// are written through COPY connections. Otherwise those writers wait for the
// deletes while their caller waits for COPY to finish before committing them.
// Persisting the rewound checkpoint in the same transaction also makes a crash
// between rollback and replacement safe: reconnect will replay that block.
template <typename Work, typename Pipeline, typename Connection, typename Rollback>
void commit_fork_rollback(Connection& connection, Rollback&& rollback) {
    Work transaction(connection);
    Pipeline pipeline(transaction);
    std::forward<Rollback>(rollback)(transaction, pipeline);
    pipeline.complete();
    while (!pipeline.empty())
        pipeline.retrieve();
    transaction.commit();
}

} // namespace state_history::pg
