# PostgreSQL fork rollback and COPY

When SHiP replaces an already indexed block, `fill-pg` removes that block and
its descendants. Previously the delete transaction stayed open while the new
branch was copied on separate connections. Replacing rows with the same keys
made COPY wait for the old transaction, while that transaction's caller waited
for COPY before committing. PostgreSQL reports idle deletes and blocked COPY
sessions rather than a detectable database-only deadlock.

The rollback now commits its deletes and the checkpoint rewind together before
replacement COPY starts. A reader can temporarily see the valid common prefix.
It cannot see a checkpoint claiming that the removed branch is still indexed.
A crash or failed replacement leaves that rewound checkpoint in place; normal
startup cleanup removes any partially copied replacement and requests replay.
Previous-block mismatches and SQL errors abort the entire rollback transaction.
The normal bulk-copy path and SHiP acknowledgement behavior are unchanged.

The PostgreSQL regression uses the same rollback helper as the production
consumer. It reproduces the original wait using a short lock timeout, checks
replacement on a separate connection, replays a partially copied replacement,
and checks that validation and SQL failures preserve the old branch/checkpoint.

Build `fork_rollback_tests` with the other CMake targets. It requires a disposable
database named exactly `history_tools_fork_test` and refuses other database names.
Set the usual PG connection environment without putting credentials in source:

```sh
export PGDATABASE=history_tools_fork_test
HISTORY_TEST_POSTGRES=1 ctest --test-dir build -R fork_rollback_tests --output-on-failure
```

The test creates and removes only its own `fork_rollback_test` schema. Without
`HISTORY_TEST_POSTGRES` it is marked skipped, not passed. Run it explicitly before
releasing a change to this transaction path; use an isolated test database.
