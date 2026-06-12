# MiniDB — C++ Tietokantamoottori

## Yleiskatsaus

SQLite-tyylinen upotettu relaatiotietokantamoottori C++17:lla. Tukee SQL-kyselyitä, ACID-transaktioita, B+Tree-indeksejä ja levylle tallennettavaa sivupohjaista tallennusta.

Projekti on suunniteltu niin, että jokainen moduuli on itsenäinen kokonaisuus, jonka voi antaa erilliselle agentille toteutettavaksi.

---

## Arkkitehtuuri

```
┌─────────────────────────────────────────────────┐
│                   SQL-rajapinta                  │
│              (REPL / C++ API / CLI)              │
├─────────────────────────────────────────────────┤
│                                                 │
│  ┌───────────┐  ┌───────────┐  ┌─────────────┐ │
│  │  Tokenizer│→ │  Parser   │→ │  Planner /  │ │
│  │  (Lexer)  │  │  (AST)    │  │  Optimizer  │ │
│  └───────────┘  └───────────┘  └──────┬──────┘ │
│                                       │         │
│                              ┌────────▼───────┐ │
│                              │   Executor     │ │
│                              │  (Volcano)     │ │
│                              └────────┬───────┘ │
│                                       │         │
│  ┌───────────────┐  ┌────────────────▼───────┐ │
│  │  Transaction   │  │   Catalog / Schema     │ │
│  │  Manager       │  │   Manager              │ │
│  └───────┬───────┘  └────────────────────────┘ │
│          │                                      │
│  ┌───────▼───────┐  ┌────────────────────────┐ │
│  │  WAL (Write-  │  │   B+Tree Index         │ │
│  │  Ahead Log)   │  │   Manager              │ │
│  └───────┬───────┘  └───────────┬────────────┘ │
│          │                      │               │
│  ┌───────▼──────────────────────▼─────────────┐ │
│  │         Buffer Pool Manager                │ │
│  │         (sivuvälimuisti)                    │ │
│  └───────────────────┬────────────────────────┘ │
│                      │                          │
│  ┌───────────────────▼────────────────────────┐ │
│  │         Disk Manager (I/O)                 │ │
│  │         (.minidb tiedosto)                 │ │
│  └────────────────────────────────────────────┘ │
│                                                 │
└─────────────────────────────────────────────────┘
```

---

## Moduulit ja vastuunjako

### Moduuli 1: Disk Manager (`src/storage/disk_manager.hpp`)

**Vastuu:** Levyn I/O — luku ja kirjoitus sivukohtaisesti.

**Tietorakenteet:**
```cpp
constexpr size_t PAGE_SIZE = 4096; // 4 KB

class DiskManager {
public:
    explicit DiskManager(const std::string& db_file);

    void read_page(page_id_t page_id, char* data);
    void write_page(page_id_t page_id, const char* data);
    page_id_t allocate_page();
    void deallocate_page(page_id_t page_id);

    // WAL-operaatiot
    void write_log(const char* data, size_t len);
    void read_log(char* data, size_t len, size_t offset);

private:
    std::fstream db_file_;
    std::fstream log_file_;
    page_id_t next_page_id_;
};
```

**Tiedostoformaatti:**
- Sivu 0 = metasivu (magic number, versio, sivumäärä, vapaat sivut)
- Sivut 1..N = data-/indeksisivuja
- Erillinen `.wal` -tiedosto lokille

**Riippuvuudet:** Ei mitään (alin kerros).

---

### Moduuli 2: Buffer Pool Manager (`src/storage/buffer_pool.hpp`)

**Vastuu:** Sivujen välimuisti muistissa. LRU-eviction. Pin/unpin-mekanismi.

```cpp
class BufferPoolManager {
public:
    BufferPoolManager(size_t pool_size, DiskManager* disk_mgr);

    Page* fetch_page(page_id_t page_id);
    Page* new_page();
    bool unpin_page(page_id_t page_id, bool is_dirty);
    bool flush_page(page_id_t page_id);
    void flush_all_pages();

private:
    size_t pool_size_;
    Page* pages_;                                    // sivutaulukko
    std::unordered_map<page_id_t, frame_id_t> page_table_;
    LRUReplacer replacer_;
    std::list<frame_id_t> free_list_;
    DiskManager* disk_manager_;
    std::mutex latch_;
};

struct Page {
    char data[PAGE_SIZE];
    page_id_t page_id = INVALID_PAGE_ID;
    int pin_count = 0;
    bool is_dirty = false;
    std::shared_mutex rwlatch;
};
```

**LRU Replacer:**
```cpp
class LRUReplacer {
public:
    bool evict(frame_id_t* frame_id);  // poista vähiten käytetty
    void pin(frame_id_t frame_id);      // poista eviction-listalta
    void unpin(frame_id_t frame_id);    // lisää eviction-listalle
    size_t size() const;
};
```

**Riippuvuudet:** Disk Manager.

---

### Moduuli 3: B+Tree Index (`src/index/bptree.hpp`)

**Vastuu:** Järjestetty indeksi avain→RID-hauille. Tukee insert, delete, point query, range scan.

```cpp
template <typename KeyType, typename ValueType, typename KeyComparator>
class BPlusTree {
public:
    BPlusTree(const std::string& name, BufferPoolManager* bpm,
              KeyComparator cmp, int leaf_max_size, int internal_max_size);

    bool insert(const KeyType& key, const ValueType& value);
    bool remove(const KeyType& key);
    bool get_value(const KeyType& key, std::vector<ValueType>* result);

    // Range scan iteraattori
    class Iterator {
    public:
        bool is_end() const;
        const std::pair<KeyType, ValueType>& operator*();
        Iterator& operator++();
    };

    Iterator begin();
    Iterator begin(const KeyType& key);  // aloita tietystä avaimesta
    Iterator end();

private:
    // Sivutyypit
    struct InternalNode {   // sisäinen solmu
        int size;
        KeyType keys[INTERNAL_MAX];
        page_id_t children[INTERNAL_MAX + 1];
    };

    struct LeafNode {       // lehtisolmu
        int size;
        KeyType keys[LEAF_MAX];
        ValueType values[LEAF_MAX];
        page_id_t next_leaf;  // linkitetty lista range scanille
    };

    page_id_t root_page_id_;
    BufferPoolManager* buffer_pool_manager_;
    KeyComparator comparator_;

    // Split & merge -operaatiot
    void split_leaf(LeafNode* node, page_id_t page_id);
    void split_internal(InternalNode* node, page_id_t page_id);
    void coalesce_or_redistribute(/* ... */);
};
```

**Riippuvuudet:** Buffer Pool Manager.

---

### Moduuli 4: Catalog / Schema Manager (`src/catalog/catalog.hpp`)

**Vastuu:** Tietokannan metatiedot — taulut, sarakkeet, indeksit, tyypit.

```cpp
enum class TypeId : uint8_t {
    BOOLEAN, INTEGER, BIGINT, FLOAT, DOUBLE, VARCHAR, TIMESTAMP
};

struct Column {
    std::string name;
    TypeId type;
    uint32_t length;       // VARCHAR max pituus
    bool nullable;
    bool primary_key;
};

struct Schema {
    std::vector<Column> columns;
    uint32_t tuple_size() const;  // rivin koko tavuina
    uint32_t column_offset(uint32_t col_idx) const;
};

struct TableInfo {
    std::string name;
    Schema schema;
    page_id_t first_page_id;  // heap-tiedoston ensimmäinen sivu
    table_oid_t oid;
};

struct IndexInfo {
    std::string name;
    std::string table_name;
    std::vector<uint32_t> key_columns;
    index_oid_t oid;
    std::unique_ptr<BPlusTree</*...*/>> index;
};

class Catalog {
public:
    TableInfo* create_table(const std::string& name, const Schema& schema);
    TableInfo* get_table(const std::string& name);
    IndexInfo* create_index(const std::string& name, const std::string& table,
                            const std::vector<std::string>& columns);
    IndexInfo* get_index(const std::string& name);
    void drop_table(const std::string& name);

private:
    std::unordered_map<std::string, std::unique_ptr<TableInfo>> tables_;
    std::unordered_map<std::string, std::unique_ptr<IndexInfo>> indexes_;
    BufferPoolManager* bpm_;
};
```

**Riippuvuudet:** Buffer Pool Manager, B+Tree.

---

### Moduuli 5: Tuple & Table Heap (`src/storage/table_heap.hpp`)

**Vastuu:** Rivien (tuple) tallennus heap-rakenteeseen. Tuples ovat sivuilla slotted page -formaatissa.

```cpp
// Record Identifier — yksilöi rivin tietokannassa
struct RID {
    page_id_t page_id;
    uint32_t slot_num;
};

// Slotted Page Layout:
// [Header | Slot Array →  ... ← Tuple Data]
//
// Header: page_id, prev_page, next_page, free_space_ptr, tuple_count
// Slot:   offset + length (tai DELETED-merkki)

class Tuple {
public:
    Tuple(std::vector<Value> values, const Schema* schema);

    Value get_value(const Schema* schema, uint32_t col_idx) const;
    void serialize_to(char* storage) const;
    void deserialize_from(const char* storage, const Schema* schema);

    RID rid;

private:
    std::vector<char> data_;
};

class TableHeap {
public:
    TableHeap(BufferPoolManager* bpm, page_id_t first_page_id);

    RID insert_tuple(const Tuple& tuple);
    bool mark_delete(const RID& rid);       // merkitse poistetuksi (ei fyysinen)
    bool update_tuple(const Tuple& new_tuple, const RID& rid);
    Tuple get_tuple(const RID& rid);
    void apply_delete(const RID& rid);      // fyysinen poisto commitin jälkeen

    // Iteraattori seq scanille
    class Iterator { /* ... */ };
    Iterator begin();
    Iterator end();

private:
    BufferPoolManager* bpm_;
    page_id_t first_page_id_;
};
```

**Riippuvuudet:** Buffer Pool Manager.

---

### Moduuli 6: SQL Tokenizer / Lexer (`src/parser/tokenizer.hpp`)

**Vastuu:** SQL-merkkijonon pilkkominen tokeneiksi.

```cpp
enum class TokenType {
    // Avainsanat
    SELECT, FROM, WHERE, INSERT, INTO, VALUES, UPDATE, SET,
    DELETE, CREATE, DROP, TABLE, INDEX, ON, AND, OR, NOT,
    JOIN, INNER, LEFT, RIGHT, OUTER, GROUP, BY, ORDER, ASC, DESC,
    HAVING, LIMIT, OFFSET, AS, NULL_TOKEN, BEGIN, COMMIT, ROLLBACK,
    PRIMARY, KEY, UNIQUE, DEFAULT, IF, EXISTS, BETWEEN, LIKE, IN, IS,

    // Tyypit
    INT_TYPE, BIGINT_TYPE, FLOAT_TYPE, DOUBLE_TYPE,
    VARCHAR_TYPE, BOOLEAN_TYPE, TIMESTAMP_TYPE,

    // Literaalit
    INTEGER_LITERAL, FLOAT_LITERAL, STRING_LITERAL, TRUE_LITERAL, FALSE_LITERAL,

    // Symbolit
    STAR, COMMA, SEMICOLON, LPAREN, RPAREN, DOT,
    EQUALS, NOT_EQUALS, LESS, LESS_EQUALS, GREATER, GREATER_EQUALS,
    PLUS, MINUS, SLASH,

    // Muut
    IDENTIFIER, END_OF_INPUT, UNKNOWN
};

struct Token {
    TokenType type;
    std::string value;
    size_t line;
    size_t column;
};

class Tokenizer {
public:
    explicit Tokenizer(const std::string& sql);
    std::vector<Token> tokenize();

private:
    std::string input_;
    size_t pos_ = 0;
    size_t line_ = 1;
    size_t col_ = 1;

    Token next_token();
    Token read_identifier_or_keyword();
    Token read_number();
    Token read_string();
    void skip_whitespace();
    void skip_comment();
};
```

**Riippuvuudet:** Ei mitään (itsenäinen).

---

### Moduuli 7: SQL Parser (`src/parser/parser.hpp`)

**Vastuu:** Token-virran muuntaminen AST-puuksi (Abstract Syntax Tree).

```cpp
// === AST-solmut ===

// Lausekkeet (expressions)
struct Expr {
    virtual ~Expr() = default;
};

struct ColumnRef : Expr {
    std::string table;   // valinnainen
    std::string column;
};

struct LiteralExpr : Expr {
    Value value;  // INTEGER, FLOAT, STRING, BOOL, NULL
};

struct BinaryExpr : Expr {
    enum Op { EQ, NE, LT, LE, GT, GE, AND, OR, ADD, SUB, MUL, DIV, LIKE };
    Op op;
    std::unique_ptr<Expr> left, right;
};

struct UnaryExpr : Expr {
    enum Op { NOT, NEGATE, IS_NULL, IS_NOT_NULL };
    Op op;
    std::unique_ptr<Expr> operand;
};

struct FunctionExpr : Expr {
    std::string name;  // COUNT, SUM, AVG, MIN, MAX
    std::vector<std::unique_ptr<Expr>> args;
    bool distinct = false;
};

// === Statement-tyypit ===

struct Statement {
    virtual ~Statement() = default;
};

struct SelectStatement : Statement {
    std::vector<std::unique_ptr<Expr>> select_list; // tai STAR
    std::vector<TableRef> from;
    std::vector<JoinClause> joins;
    std::unique_ptr<Expr> where;
    std::vector<std::unique_ptr<Expr>> group_by;
    std::unique_ptr<Expr> having;
    std::vector<OrderByItem> order_by;
    int64_t limit = -1;
    int64_t offset = 0;
};

struct InsertStatement : Statement {
    std::string table;
    std::vector<std::string> columns;  // tyhjä = kaikki
    std::vector<std::vector<std::unique_ptr<Expr>>> values;
};

struct UpdateStatement : Statement {
    std::string table;
    std::vector<std::pair<std::string, std::unique_ptr<Expr>>> assignments;
    std::unique_ptr<Expr> where;
};

struct DeleteStatement : Statement {
    std::string table;
    std::unique_ptr<Expr> where;
};

struct CreateTableStatement : Statement {
    std::string table;
    std::vector<Column> columns;
    bool if_not_exists = false;
};

struct CreateIndexStatement : Statement {
    std::string index_name;
    std::string table;
    std::vector<std::string> columns;
    bool unique = false;
};

struct DropTableStatement : Statement {
    std::string table;
    bool if_exists = false;
};

struct BeginStatement : Statement {};
struct CommitStatement : Statement {};
struct RollbackStatement : Statement {};

// === Parser ===

class Parser {
public:
    explicit Parser(std::vector<Token> tokens);
    std::unique_ptr<Statement> parse();

private:
    std::vector<Token> tokens_;
    size_t pos_ = 0;

    // Recursive descent
    std::unique_ptr<Statement> parse_select();
    std::unique_ptr<Statement> parse_insert();
    std::unique_ptr<Statement> parse_update();
    std::unique_ptr<Statement> parse_delete();
    std::unique_ptr<Statement> parse_create();
    std::unique_ptr<Statement> parse_drop();

    // Expression parsing (Pratt parser / precedence climbing)
    std::unique_ptr<Expr> parse_expression(int precedence = 0);
    std::unique_ptr<Expr> parse_primary();

    // Apufunktiot
    Token& peek();
    Token& advance();
    Token expect(TokenType type);
    bool match(TokenType type);
};
```

**Riippuvuudet:** Tokenizer, Catalog (tyyppitietoja varten).

---

### Moduuli 8: Query Planner & Optimizer (`src/planner/planner.hpp`)

**Vastuu:** AST → looginen suunnitelma → fysikaalinen suunnitelma.

```cpp
// Loogiset operaattorit
enum class PlanNodeType {
    SEQ_SCAN, INDEX_SCAN, FILTER, PROJECTION, HASH_JOIN,
    NESTED_LOOP_JOIN, SORT, LIMIT, AGGREGATE, INSERT,
    UPDATE, DELETE, CREATE_TABLE, CREATE_INDEX
};

struct PlanNode {
    PlanNodeType type;
    Schema output_schema;
    std::vector<std::unique_ptr<PlanNode>> children;
    virtual ~PlanNode() = default;
};

struct SeqScanPlan : PlanNode {
    std::string table_name;
    std::unique_ptr<Expr> predicate;  // pushdown filter
};

struct IndexScanPlan : PlanNode {
    std::string table_name;
    std::string index_name;
    std::unique_ptr<Expr> key_predicate;
};

struct HashJoinPlan : PlanNode {
    std::unique_ptr<Expr> left_key;
    std::unique_ptr<Expr> right_key;
};

struct SortPlan : PlanNode {
    std::vector<OrderByItem> order_by;
};

struct AggregatePlan : PlanNode {
    std::vector<std::unique_ptr<Expr>> group_by;
    std::vector<AggregateExpr> aggregates; // SUM, COUNT, AVG, MIN, MAX
};

// Planner
class Planner {
public:
    Planner(Catalog* catalog);
    std::unique_ptr<PlanNode> plan(const Statement& stmt);

private:
    std::unique_ptr<PlanNode> plan_select(const SelectStatement& stmt);
    std::unique_ptr<PlanNode> plan_insert(const InsertStatement& stmt);
    // ...
};

// Optimizer — yksinkertaiset rule-based-säännöt
class Optimizer {
public:
    std::unique_ptr<PlanNode> optimize(std::unique_ptr<PlanNode> plan);

private:
    // Sääntöjä:
    void push_down_predicates(PlanNode* plan);     // WHERE → lähemmäs scania
    void choose_index_scan(PlanNode* plan);         // SeqScan → IndexScan jos indeksi löytyy
    void reorder_joins(PlanNode* plan);             // pienin taulu ensin
};
```

**Riippuvuudet:** Parser (AST), Catalog.

---

### Moduuli 9: Executor (Volcano Model) (`src/executor/executor.hpp`)

**Vastuu:** Suunnitelman suoritus rivi kerrallaan (pull-based iterator model).

```cpp
class Executor {
public:
    virtual void init() = 0;
    virtual bool next(Tuple* tuple) = 0;  // palauttaa false kun rivit loppuvat
    virtual const Schema& output_schema() const = 0;
    virtual ~Executor() = default;
};

class SeqScanExecutor : public Executor {
public:
    SeqScanExecutor(const SeqScanPlan* plan, TableHeap* table, const Schema* schema);
    void init() override;
    bool next(Tuple* tuple) override;

private:
    TableHeap::Iterator iter_;
    const SeqScanPlan* plan_;
    std::unique_ptr<ExprEvaluator> predicate_;
};

class IndexScanExecutor : public Executor {
    // B+Tree iteraattorin avulla
};

class FilterExecutor : public Executor {
    // Kutsuu child.next() ja tarkistaa ehdon
};

class ProjectionExecutor : public Executor {
    // Poimii halutut sarakkeet
};

class HashJoinExecutor : public Executor {
    // Vaihe 1: build hash table pienemmästä lapsesta
    // Vaihe 2: probe isommasta lapsesta
    std::unordered_map<Value, std::vector<Tuple>> hash_table_;
};

class SortExecutor : public Executor {
    // Kerää kaikki rivit init():ssä, lajittelee
    std::vector<Tuple> sorted_;
    size_t cursor_ = 0;
};

class AggregateExecutor : public Executor {
    // GROUP BY → hash map, aggregaattifunktiot
    std::unordered_map<std::vector<Value>, AggState> groups_;
};

class InsertExecutor : public Executor {
    // Lisää rivit TableHeapiin ja päivittää indeksit
};

class UpdateExecutor : public Executor {
    // Hakee vanhan rivin, päivittää, tallentaa
};

class DeleteExecutor : public Executor {
    // Merkitsee rivit poistetuiksi
};

// Executor factory
class ExecutorEngine {
public:
    ExecutorEngine(Catalog* catalog, BufferPoolManager* bpm);
    std::unique_ptr<Executor> create_executor(const PlanNode* plan);

    // Kätevä suoritusmetodi
    std::vector<Tuple> execute(const std::string& sql);
};
```

**Riippuvuudet:** Planner, Table Heap, B+Tree, Catalog.

---

### Moduuli 10: Transaction Manager & WAL (`src/concurrency/txn_manager.hpp`)

**Vastuu:** ACID-transaktiot. Write-Ahead Logging. Crash recovery.

```cpp
enum class TxnState { GROWING, SHRINKING, COMMITTED, ABORTED };

class Transaction {
public:
    txn_id_t txn_id;
    TxnState state = TxnState::GROWING;

    // Undo-operaatiot rollbackia varten
    std::vector<WriteRecord> write_set_;
    // Lukotetut resurssit
    std::unordered_set<RID> shared_locks_;
    std::unordered_set<RID> exclusive_locks_;
};

// WAL Log Records
enum class LogRecordType {
    BEGIN, COMMIT, ABORT,
    INSERT, DELETE, UPDATE,
    CHECKPOINT
};

struct LogRecord {
    lsn_t lsn;              // Log Sequence Number
    txn_id_t txn_id;
    LogRecordType type;
    lsn_t prev_lsn;         // edellinen saman txn:n loki

    // INSERT/DELETE/UPDATE -kentät
    RID rid;
    Tuple old_tuple;         // undo
    Tuple new_tuple;         // redo
};

class LogManager {
public:
    lsn_t append_log(const LogRecord& record);
    void flush(lsn_t up_to_lsn);  // force flush levylle

private:
    std::vector<char> log_buffer_;
    lsn_t next_lsn_ = 0;
    std::mutex latch_;
    DiskManager* disk_manager_;
};

class TransactionManager {
public:
    Transaction* begin();
    void commit(Transaction* txn);
    void abort(Transaction* txn);

private:
    LogManager* log_manager_;
    LockManager* lock_manager_;
    std::atomic<txn_id_t> next_txn_id_{0};
};

// Lock Manager — 2PL (Two-Phase Locking)
class LockManager {
public:
    bool lock_shared(Transaction* txn, const RID& rid);
    bool lock_exclusive(Transaction* txn, const RID& rid);
    bool unlock(Transaction* txn, const RID& rid);

private:
    struct LockRequest {
        txn_id_t txn_id;
        enum { SHARED, EXCLUSIVE } mode;
        bool granted = false;
    };

    std::unordered_map<RID, std::list<LockRequest>> lock_table_;
    std::mutex latch_;
    std::condition_variable cv_;
};

// Recovery — ARIES-tyylinen
class RecoveryManager {
public:
    void recover();  // kutsutaan käynnistyksessä

private:
    void analysis_pass();    // etsi aktiiviset transaktiot
    void redo_pass();        // toista committoidut operaatiot
    void undo_pass();        // peru keskeneräiset transaktiot
};
```

**Riippuvuudet:** Disk Manager, Log Manager, Buffer Pool.

---

### Moduuli 11: REPL / CLI (`src/shell/repl.hpp`)

**Vastuu:** Interaktiivinen komentorivi ja tulosten tulostus.

```cpp
class REPL {
public:
    REPL(const std::string& db_path);
    void run();

private:
    std::unique_ptr<ExecutorEngine> engine_;

    void execute_and_print(const std::string& sql);
    void print_table(const std::vector<Tuple>& rows, const Schema& schema);
    void print_help();
    void handle_meta_command(const std::string& cmd);
    // .tables, .schema, .indexes, .quit, .help
};
```

**Riippuvuudet:** Kaikki ylemmät moduulit.

---

## Hakemistorakenne

```
minidb/
├── CMakeLists.txt
├── README.md
├── src/
│   ├── main.cpp                    # Entry point (REPL)
│   ├── common/
│   │   ├── types.hpp               # page_id_t, txn_id_t, RID, Value
│   │   ├── config.hpp              # PAGE_SIZE, BUFFER_POOL_SIZE
│   │   └── exception.hpp           # MiniDBException hierarkia
│   ├── storage/
│   │   ├── disk_manager.hpp/cpp
│   │   ├── page.hpp
│   │   ├── buffer_pool.hpp/cpp
│   │   ├── lru_replacer.hpp/cpp
│   │   ├── table_heap.hpp/cpp
│   │   └── tuple.hpp/cpp
│   ├── index/
│   │   ├── bptree.hpp/cpp
│   │   └── bptree_iterator.hpp
│   ├── catalog/
│   │   ├── catalog.hpp/cpp
│   │   └── schema.hpp/cpp
│   ├── parser/
│   │   ├── tokenizer.hpp/cpp
│   │   ├── parser.hpp/cpp
│   │   ├── ast.hpp                 # Kaikki AST-nodet
│   │   └── expr_evaluator.hpp/cpp  # Lausekkeiden evaluointi
│   ├── planner/
│   │   ├── planner.hpp/cpp
│   │   ├── optimizer.hpp/cpp
│   │   └── plan_nodes.hpp
│   ├── executor/
│   │   ├── executor.hpp
│   │   ├── seq_scan_executor.cpp
│   │   ├── index_scan_executor.cpp
│   │   ├── filter_executor.cpp
│   │   ├── projection_executor.cpp
│   │   ├── hash_join_executor.cpp
│   │   ├── sort_executor.cpp
│   │   ├── aggregate_executor.cpp
│   │   ├── insert_executor.cpp
│   │   ├── update_executor.cpp
│   │   ├── delete_executor.cpp
│   │   └── executor_engine.hpp/cpp
│   ├── concurrency/
│   │   ├── transaction.hpp/cpp
│   │   ├── txn_manager.hpp/cpp
│   │   ├── lock_manager.hpp/cpp
│   │   ├── log_manager.hpp/cpp
│   │   └── recovery_manager.hpp/cpp
│   └── shell/
│       └── repl.hpp/cpp
├── tests/
│   ├── storage/
│   │   ├── disk_manager_test.cpp
│   │   ├── buffer_pool_test.cpp
│   │   └── table_heap_test.cpp
│   ├── index/
│   │   └── bptree_test.cpp
│   ├── parser/
│   │   ├── tokenizer_test.cpp
│   │   └── parser_test.cpp
│   ├── executor/
│   │   ├── executor_test.cpp
│   │   └── integration_test.cpp   # End-to-end SQL-testit
│   └── concurrency/
│       ├── lock_manager_test.cpp
│       └── recovery_test.cpp
└── benchmarks/
    ├── insert_bench.cpp
    ├── scan_bench.cpp
    └── join_bench.cpp
```

---

## Tuettu SQL-syntaksi

```sql
-- DDL
CREATE TABLE users (
    id INTEGER PRIMARY KEY,
    name VARCHAR(100) NOT NULL,
    email VARCHAR(200),
    age INTEGER DEFAULT 0,
    created_at TIMESTAMP
);

CREATE INDEX idx_users_email ON users (email);
CREATE UNIQUE INDEX idx_users_name ON users (name);
DROP TABLE IF EXISTS users;

-- DML
INSERT INTO users (id, name, email, age) VALUES (1, 'Alice', 'alice@test.com', 30);
INSERT INTO users VALUES (2, 'Bob', 'bob@test.com', 25);

SELECT name, age FROM users WHERE age > 25 ORDER BY name ASC;
SELECT u.name, o.total
  FROM users u
  INNER JOIN orders o ON u.id = o.user_id
  WHERE o.total > 100;
SELECT department, COUNT(*), AVG(salary) FROM employees GROUP BY department HAVING COUNT(*) > 5;
SELECT * FROM users LIMIT 10 OFFSET 20;

UPDATE users SET age = 31 WHERE name = 'Alice';
DELETE FROM users WHERE age < 18;

-- Transactions
BEGIN;
INSERT INTO accounts VALUES (1, 1000.00);
UPDATE accounts SET balance = balance - 100 WHERE id = 1;
COMMIT;

ROLLBACK;
```

---

## Toteutusjärjestys (agentfarmille)

Projekti rakennetaan alhaalta ylöspäin. Jokainen vaihe on itsenäisesti testattava.

### Vaihe 1 — Pohja (viikko 1)
| Prioriteetti | Moduuli | Agentti | Valmis kun |
|---|---|---|---|
| 1 | `common/types.hpp` | Agentti A | Tyyppit kääntyvät |
| 2 | Disk Manager | Agentti A | Sivujen luku/kirjoitus toimii |
| 3 | LRU Replacer | Agentti B | Eviction-testit menevät läpi |
| 4 | Buffer Pool | Agentti B | Pin/unpin/flush toimii |

### Vaihe 2 — Tallennus (viikko 2)
| Prioriteetti | Moduuli | Agentti | Valmis kun |
|---|---|---|---|
| 5 | Tuple + Schema | Agentti C | Serialisointi/deserialisointi ok |
| 6 | Table Heap | Agentti C | Insert/delete/scan toimii |
| 7 | B+Tree | Agentti D | Insert/delete/range scan + split/merge |
| 8 | Catalog | Agentti C | CREATE TABLE tallentuu |

### Vaihe 3 — SQL-kerros (viikko 3)
| Prioriteetti | Moduuli | Agentti | Valmis kun |
|---|---|---|---|
| 9 | Tokenizer | Agentti E | Kaikki tokenit tunnistetaan |
| 10 | Parser | Agentti E | AST-puu syntyy kaikille lauseille |
| 11 | Planner | Agentti F | SELECT/INSERT/UPDATE/DELETE suunnitelmat |
| 12 | Optimizer | Agentti F | Predicate pushdown, index selection |

### Vaihe 4 — Suoritus (viikko 4)
| Prioriteetti | Moduuli | Agentti | Valmis kun |
|---|---|---|---|
| 13 | SeqScan + Filter | Agentti G | SELECT WHERE toimii |
| 14 | Insert/Update/Delete | Agentti G | DML-operaatiot ok |
| 15 | HashJoin | Agentti H | JOIN-kyselyt palauttavat oikeat rivit |
| 16 | Sort + Aggregate | Agentti H | ORDER BY, GROUP BY, HAVING |
| 17 | Projection + Limit | Agentti G | Täydellinen SELECT |

### Vaihe 5 — Transaktiot (viikko 5)
| Prioriteetti | Moduuli | Agentti | Valmis kun |
|---|---|---|---|
| 18 | Lock Manager | Agentti I | Shared/exclusive lukot, deadlock detection |
| 19 | Log Manager + WAL | Agentti I | Lokit kirjoittuvat levylle |
| 20 | Transaction Manager | Agentti I | BEGIN/COMMIT/ROLLBACK |
| 21 | Recovery Manager | Agentti I | Crash recovery -testi läpi |

### Vaihe 6 — Viimeistely (viikko 6)
| Prioriteetti | Moduuli | Agentti | Valmis kun |
|---|---|---|---|
| 22 | REPL | Agentti J | Interaktiivinen shell toimii |
| 23 | Integration tests | Kaikki | End-to-end SQL ok |
| 24 | Benchmarks | Agentti J | Suorituskykymittaukset |

---

## Agentfarm-strategia

### Rinnakkaisuus
- **Vaihe 1–2:** Agentit A+B ja C+D voivat toimia rinnakkain (A+B tekee storage-kerrosta, C+D odottaa buffer poolia mutta voi aloittaa Tuple/Schema-tyypit)
- **Vaihe 3:** E (parser) ja F (planner) voivat aloittaa rinnakkain — parser ei tarvitse tallennusta, planner tarvitsee vain Catalogin rajapinnan
- **Vaihe 4:** G ja H rinnakkain eri executoreilla
- **Vaihe 5:** I voi aloittaa Lock Managerin heti vaiheessa 3

### Rajapintasopimukset
Jokaisen moduulin julkinen `.hpp`-rajapinta lukitaan ennen toteutusta. Agentit saavat muuttaa vain `.cpp`-tiedostoja ja moduulinsisäisiä privaatteja rakenteita.

### Testausstrategia
- Jokainen moduuli tulee `tests/`-hakemistoon vastaavalla testillä
- Google Test (gtest) -kehikko
- CI: CMake build + ctest kaikille moduuleille
- Integration test: SQL-kyselyt tekstitiedostosta → odotetut tulokset

### Kommunikaatio agenttien välillä
- Header-tiedostot ovat "sopimuksia" — agentti ei saa muuttaa toisen moduulin headeria ilman koordinointia
- Jokainen agentti dokumentoi moduulinsa `README.md`:ssä: rajapinta, riippuvuudet, rajoitukset
- Tyyppimuutokset `common/types.hpp`:ssä vaativat kaikkien agenttien huomion

---

## Build-järjestelmä

```cmake
# CMakeLists.txt (yksinkertaistettu)
cmake_minimum_required(VERSION 3.16)
project(minidb LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Varoitukset päälle
add_compile_options(-Wall -Wextra -Wpedantic)

# Pääohjelma
add_executable(minidb
    src/main.cpp
    src/storage/disk_manager.cpp
    src/storage/buffer_pool.cpp
    src/storage/lru_replacer.cpp
    src/storage/table_heap.cpp
    src/storage/tuple.cpp
    src/index/bptree.cpp
    src/catalog/catalog.cpp
    src/catalog/schema.cpp
    src/parser/tokenizer.cpp
    src/parser/parser.cpp
    src/parser/expr_evaluator.cpp
    src/planner/planner.cpp
    src/planner/optimizer.cpp
    src/executor/executor_engine.cpp
    src/executor/seq_scan_executor.cpp
    src/executor/index_scan_executor.cpp
    src/executor/filter_executor.cpp
    src/executor/projection_executor.cpp
    src/executor/hash_join_executor.cpp
    src/executor/sort_executor.cpp
    src/executor/aggregate_executor.cpp
    src/executor/insert_executor.cpp
    src/executor/update_executor.cpp
    src/executor/delete_executor.cpp
    src/concurrency/txn_manager.cpp
    src/concurrency/lock_manager.cpp
    src/concurrency/log_manager.cpp
    src/concurrency/recovery_manager.cpp
    src/shell/repl.cpp
)

target_include_directories(minidb PRIVATE src/)

# Testit
enable_testing()
find_package(GTest REQUIRED)

# Esimerkki yhdestä testistä
add_executable(buffer_pool_test tests/storage/buffer_pool_test.cpp
    src/storage/buffer_pool.cpp src/storage/disk_manager.cpp src/storage/lru_replacer.cpp)
target_include_directories(buffer_pool_test PRIVATE src/)
target_link_libraries(buffer_pool_test GTest::gtest_main)
add_test(NAME buffer_pool_test COMMAND buffer_pool_test)
```
