# MiniDB

**[Suomeksi](#suomeksi) | [In English](#in-english)**

A SQLite-style embedded relational database engine written entirely from
scratch in C++17 — disk-backed storage, a B+Tree index, a full SQL pipeline
(tokenizer → parser → planner → executor), ACID transactions with
write-ahead logging, and an interactive REPL plus a graphical demo
application.

---

## Suomeksi

MiniDB on kokonaan tyhjästä rakennettu, SQLite-tyylinen relaatiotieto-
kantamoottori C++17:llä. Mukana on levylle tallentuva sivupohjainen
tallennuskerros, B+Tree-indeksi, täysi SQL-liukuhihna (tokenisointi →
jäsennys → suunnittelu → suoritus), ACID-transaktiot write-ahead-lokilla,
tekstipohjainen komentorivikäyttöliittymä (REPL) sekä graafinen
demo-sovellus.

### Ominaisuudet

- **SQL-tuki**: `CREATE TABLE`/`DROP TABLE`/`CREATE INDEX`/`DROP INDEX`,
  `INSERT`/`UPDATE`/`DELETE`, `SELECT` jossa `WHERE`, `ORDER BY`,
  `LIMIT`/`OFFSET`, `GROUP BY`/`HAVING`, aggregaattifunktiot (`COUNT`,
  `SUM`, `AVG`, `MIN`, `MAX`, myös `DISTINCT`), taulualiakset ja
  `[INNER] JOIN`/`LEFT [OUTER] JOIN` (myös useamman taulun ketjuina).
- **Kolmiarvoinen NULL-logiikka**: SQL-standardin mukainen `NULL = UNKNOWN`
  propagoituu `AND`/`OR`/`NOT`:n ja vertailujen läpi.
- **ACID-transaktiot**: `BEGIN`/`COMMIT`/`ROLLBACK`,
  `SAVEPOINT`/`RELEASE SAVEPOINT`/`ROLLBACK TO SAVEPOINT`, write-ahead-loki
  (WAL) kestävyyttä ja palautusta varten.
- **B+Tree-indeksi** nopeuttamaan tasmäyshakuja kokonaislukusarakkeilla.
- **Kaksi käyttöliittymää**: tekstipohjainen REPL (`minidb.exe`) ja
  Dear ImGui -pohjainen graafinen demo-sovellus (`minidb_gui.exe`) jossa
  on sekä ohjattu esimerkkikävely että vapaa SQL-konsoli.

### Kääntäminen (Windows, MinGW-w64 + CMake)

```sh
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
```

### Testit

```sh
ctest --test-dir build --output-on-failure
```

832/832 testiä vihreänä (GoogleTest), build puhdas ilman varoituksia
(`-Wall -Wextra -Wpedantic`, ei koske vendoroitua kolmannen osapuolen
koodia).

### Käytön aloitus

```sh
build\minidb.exe oma_tietokanta.db
```

tai graafinen demo:

```sh
build\minidb_gui.exe
```

**Täysi suomenkielinen käyttöohje** (kaikki tuetut SQL-komennot
esimerkein, tunnetut rajoitukset): [docs/kayttoohje.md](docs/kayttoohje.md)

Arkkitehtuuri- ja moduulisuunnitelma: [tietokantamoottori-suunnitelma.md](tietokantamoottori-suunnitelma.md)

### Lisenssi

MIT – katso [LICENSE](LICENSE). Vapaasti käytettävissä, muokattavissa ja
jaettavissa, myös kaupallisesti.

---

## In English

MiniDB is a SQLite-style relational database engine, built entirely from
scratch in C++17. It includes a disk-backed, page-based storage layer, a
B+Tree index, a complete SQL pipeline (tokenizer → parser → planner →
executor), ACID transactions with write-ahead logging, a text-mode
interactive REPL, and a graphical demo application.

### Features

- **SQL support**: `CREATE TABLE`/`DROP TABLE`/`CREATE INDEX`/`DROP INDEX`,
  `INSERT`/`UPDATE`/`DELETE`, `SELECT` with `WHERE`, `ORDER BY`,
  `LIMIT`/`OFFSET`, `GROUP BY`/`HAVING`, aggregate functions (`COUNT`,
  `SUM`, `AVG`, `MIN`, `MAX`, including `DISTINCT`), table aliases, and
  `[INNER] JOIN`/`LEFT [OUTER] JOIN` (including chains of more than two
  tables).
- **Three-valued NULL logic**: standard SQL `NULL = UNKNOWN` semantics
  propagate correctly through `AND`/`OR`/`NOT` and comparisons.
- **ACID transactions**: `BEGIN`/`COMMIT`/`ROLLBACK`,
  `SAVEPOINT`/`RELEASE SAVEPOINT`/`ROLLBACK TO SAVEPOINT`, backed by a
  write-ahead log (WAL) for durability and recovery.
- **B+Tree index** for fast equality lookups on integer columns.
- **Two front ends**: a text-mode REPL (`minidb.exe`) and a Dear ImGui
  graphical demo application (`minidb_gui.exe`) offering both a guided
  walkthrough and a free-form SQL console.

### Build (Windows, MinGW-w64 + CMake)

```sh
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
```

### Tests

```sh
ctest --test-dir build --output-on-failure
```

832/832 tests passing (GoogleTest), clean build with no warnings
(`-Wall -Wextra -Wpedantic`, vendored third-party sources excluded).

### Getting started

```sh
build\minidb.exe my_database.db
```

or the graphical demo:

```sh
build\minidb_gui.exe
```

**Full SQL command reference with examples**:
[docs/user_guide.md](docs/user_guide.md) (English) /
[docs/kayttoohje.md](docs/kayttoohje.md) (Finnish) — both cover the same
commands with the same verified-working examples.

Architecture and module plan: [tietokantamoottori-suunnitelma.md](tietokantamoottori-suunnitelma.md) (in Finnish).

### License

MIT – see [LICENSE](LICENSE). Free to use, modify, and distribute,
including for commercial purposes.

### Third-party dependencies

GoogleTest (BSD-3-Clause), spdlog (MIT), Dear ImGui (MIT), and GLFW
(zlib/libpng License) — see [LICENSES.md](LICENSES.md) for the GUI-related
dependencies specifically.
