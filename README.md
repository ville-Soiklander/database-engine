# MiniDB

A SQLite-style embedded relational database engine written in C++17. Supports
SQL queries, ACID transactions, B+Tree indexes, and disk-backed page-based
storage.

Architecture and module plan: see `tietokantamoottori-suunnitelma.md` (in Finnish).

## Build (Windows, MinGW-w64 + CMake)

```sh
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
```

## Tests

```sh
ctest --test-dir build --output-on-failure
```

## Status

- [x] Phase 1 / Module 1: `common/types.hpp` + Disk Manager
- [x] Phase 1 / Module 2: Buffer Pool Manager + LRU Replacer
- [ ] B+Tree Index
- [ ] Catalog / Schema Manager
- [ ] SQL Tokenizer & Parser
- [ ] Planner & Optimizer
- [ ] Executor
- [ ] Transaction Manager & WAL
- [ ] REPL / CLI
