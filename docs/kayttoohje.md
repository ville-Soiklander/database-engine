# MiniDB – käyttöohje

MiniDB on C++17:llä kirjoitettu, SQLite-tyylinen relaatiotietokantamoottori:
levylle tallentuva tietokanta, jota käytetään SQL-kielellä interaktiivisen
komentorivin (REPL) kautta. Tämä ohje kertoo lyhyesti, miten moottori
käännetään, käynnistetään ja mitä SQL-komentoja se tukee – oikeasti
toimivin esimerkein.

## 1. Kääntäminen (Windows, MinGW-w64 + CMake)

Jos `build`-hakemistoa ei vielä ole, luo se ja konfiguroi projekti:

```sh
cmake -S . -B build -G "MinGW Makefiles"
```

Käännä (tämä riittää myös muutosten jälkeen, kun `build`-hakemisto on jo
olemassa):

```sh
cmake --build build
```

Onnistuneen käännöksen jälkeen suoritettava ohjelma löytyy polusta
`build/minidb.exe`.

Testit voi ajaa (ei pakollista käyttöä varten) komennolla:

```sh
ctest --test-dir build --output-on-failure
```

## 2. Ohjelman käynnistys (REPL)

Käynnistä interaktiivinen istunto antamalla tietokantatiedoston polku
komentorivillä:

```sh
build\minidb.exe oma_tietokanta.db
```

Jos polkua ei anneta, MiniDB käyttää oletuksena tiedostoa `minidb.db`
nykyisessä työhakemistossa. Tiedosto luodaan automaattisesti, jos sitä ei
vielä ole. Samaan hakemistoon syntyy lisäksi `.wal`-päätteinen
lokitiedosto (write-ahead log), jota moottori käyttää transaktioiden
kestävyyteen ja palautukseen.

Istunnossa näkyy kehote `minidb> `. Jokainen SQL-lause päätetään
puolipisteellä `;` – moottori lukee rivejä, kunnes puolipiste löytyy, niin
pitkä lause voidaan jakaa myös useammalle rivillä. Pelkkä Enter ei riitä.

Istunnon voi lopettaa komennolla `.quit` tai `.exit`, tai painamalla
Ctrl+Z ja Enter (Windows-päätteen tiedoston-loppu-merkki).

Muita hyödyllisiä ns. piste-komentoja (eivät tarvitse puolipistettä):

| Komento | Mitä tekee |
|---|---|
| `.tables` | listaa kaikki tietokannan taulut |
| `.schema <taulu>` | näyttää taulun sarakkeet, tyypit ja avaimet |
| `.indexes` | listaa kaikki indeksit |
| `.help` | näyttää piste-komentojen ohjeet |
| `.quit` / `.exit` | sulkee istunnon |

Esimerkki käynnistyksestä ja lopetuksesta:

```
build\minidb.exe testi.db
minidb> CREATE TABLE t (id INTEGER);
OK (0 rows)
minidb> .quit
```

## 3. Tuetut SQL-komennot

Alla on kustakin komennosta lyhyt selitys ja yksi oikeasti toimiva
esimerkki. Esimerkit on testattu suoraan `minidb.exe`-ohjelmaa vasten.

### CREATE TABLE

Luo uuden taulun. Tuetut saraketyypit: `INT` / `INTEGER`, `BIGINT`,
`FLOAT`, `DOUBLE`, `VARCHAR(n)`, `BOOLEAN` / `BOOL`, `TIMESTAMP`.
Sarakkeelle voi merkitä `NOT NULL` ja/tai `PRIMARY KEY` (ks. kohta
"Tunnetut rajoitukset" – näitä ei valvota suoritusvaiheessa).

```sql
CREATE TABLE employees (id INTEGER PRIMARY KEY, name VARCHAR(30), dept_id INTEGER, salary DOUBLE);
CREATE TABLE departments (id INTEGER PRIMARY KEY, name VARCHAR(30));
```

### INSERT

Lisää rivin tauluun. Sarakelista on valinnainen: jos se jätetään pois,
arvot vastaavat taulun sarakejärjestystä. Jos sarake jätetään
sarakelistasta pois, sen arvoksi tulee tyypin nolla-arvo (esim. `0`), EI
NULL – jos haluat nimenomaan NULL-arvon, kirjoita se SQL:ään
eksplisiittisesti sanalla `NULL`.

```sql
INSERT INTO departments VALUES (1, 'Engineering');
INSERT INTO departments VALUES (2, 'Sales');
INSERT INTO employees VALUES (1, 'Alice', 1, 3500.0);
INSERT INTO employees VALUES (2, 'Bob', 1, 3200.0);
INSERT INTO employees VALUES (3, 'Carol', 2, 2800.0);
INSERT INTO employees VALUES (4, 'Dave', 99, 2600.0);
```

### SELECT, WHERE, ORDER BY, LIMIT

Peruskysely tukee `WHERE`-suodatusta, `ORDER BY ... ASC|DESC` -lajittelua
ja `LIMIT n [OFFSET m]` -rajausta. `*` valitsee kaikki sarakkeet.

```sql
SELECT name, salary FROM employees WHERE salary > 3000 ORDER BY salary DESC;
SELECT name FROM employees ORDER BY salary DESC LIMIT 2;
```

### JOIN (INNER ja LEFT OUTER), taulualiakset

Tuettuja liitostyyppejä ovat `[INNER] JOIN ... ON ...` ja
`LEFT [OUTER] JOIN ... ON ...`. Taulualias kirjoitetaan suoraan taulun
nimen jälkeen (`AS`-sana on valinnainen). Sarakkeet voi – ja JOIN-kyselyssä
usein pitää – täsmentää muodossa `alias.sarake`.

INNER JOIN näyttää vain rivit, joille löytyy täsmäävä pari molemmista
tauluista:

```sql
SELECT e.name, d.name FROM employees e JOIN departments d ON e.dept_id = d.id;
```

LEFT OUTER JOIN pitää mukana myös vasemman taulun rivit, joille ei löydy
täsmäävää paria – oikean puolen sarakkeet ovat tällöin `NULL` (esim.
Daven `dept_id` 99 ei täsmää mihinkään osastoon):

```sql
SELECT e.name, d.name FROM employees e LEFT JOIN departments d ON e.dept_id = d.id;
```

Tulos sisältää rivin `Dave NULL`, jossa NULL-arvo tulee oikein näkyviin
kyselytuloksessa.

### GROUP BY, HAVING ja aggregaattifunktiot

Tuetut aggregaattifunktiot ovat `COUNT(*)`, `COUNT(expr)`, `SUM`, `AVG`,
`MIN` ja `MAX` (myös `DISTINCT`-muunnos on tuettu `COUNT`/`SUM`/`AVG`:lle,
esim. `COUNT(DISTINCT dept_id)`). `GROUP BY` ryhmittelee rivit, ja
`HAVING` suodattaa ryhmiä (toisin kuin `WHERE`, `HAVING` saa sisältää
aggregaattikutsuja).

```sql
SELECT dept_id, COUNT(*), AVG(salary) FROM employees GROUP BY dept_id HAVING COUNT(*) > 1;
SELECT COUNT(*), SUM(salary), AVG(salary), MIN(salary), MAX(salary) FROM employees;
```

### UPDATE

Päivittää rivien arvoja. `WHERE` on valinnainen – jos se jätetään pois,
päivitys koskee kaikkia rivejä. Huom: sijoituslauseen oikealla puolella
voi käyttää literaalia tai toisen sarakkeen arvoa, mutta laskutoimitukset
(esim. `val + 1`) EIVÄT toimi tässä moottorissa (ks. "Tunnetut
rajoitukset") – käytä sen sijaan valmiiksi laskettua literaalia.

```sql
UPDATE employees SET salary = 3600.0 WHERE name = 'Alice';
```

### DELETE

Poistaa rivejä. `WHERE` on valinnainen – jos se jätetään pois, koko
taulun sisältö poistetaan.

```sql
DELETE FROM employees WHERE name = 'Dave';
```

### Transaktiot (BEGIN / COMMIT / ROLLBACK / SAVEPOINT)

MiniDB tukee oikeita ACID-transaktioita lokitiedoston (WAL) kautta.
`BEGIN` (tai `BEGIN TRANSACTION` / `START TRANSACTION`) avaa transaktion,
`COMMIT` vahvistaa sen ja `ROLLBACK` peruu kaikki transaktion aikana
tehdyt muutokset. Myös `SAVEPOINT nimi`, `RELEASE SAVEPOINT nimi` ja
`ROLLBACK TO SAVEPOINT nimi` toimivat. Jos lauseita ajetaan ilman
eksplisiittistä `BEGIN`-lausetta, jokainen lause ajetaan automaattisesti
omassa transaktiossaan.

```sql
BEGIN;
INSERT INTO departments VALUES (3, 'Marketing');
ROLLBACK;
SELECT * FROM departments;
```

Yllä oleva esimerkki ei lisää Marketing-osastoa, koska `ROLLBACK` peruu
sen. Jos `ROLLBACK`:in tilalla olisi `COMMIT`, rivi jäisi pysyvästi
tauluun.

### CREATE INDEX

Luo B-puu-indeksin yhdelle sarakkeelle. Tämä nopeuttaa täsmäyshakuja
(`WHERE sarake = arvo`) tuolla sarakkeella. Vain `INTEGER`/`BIGINT`-tyyppiset
sarakkeet voidaan indeksoida.

```sql
CREATE INDEX idx_emp_id ON employees (id);
```

Indeksin voi poistaa komennolla `DROP INDEX idx_emp_id;`.

## 4. Tunnetut rajoitukset

MiniDB on opetus-/harjoitusmoottori, eikä se vastaa kaikilta osin
tuotantotason tietokantaa. Seuraavat asiat on hyvä tietää etukäteen:

- **`NOT NULL`, `PRIMARY KEY` ja `UNIQUE` eivät ole pakotettuja.** Ne
  hyväksytään `CREATE TABLE`:n syntaksissa, ja `NOT NULL`/`PRIMARY KEY`
  jopa tallennetaan taulun metatietoihin (näkyvät `.schema`-komennolla),
  mutta `INSERT`/`UPDATE` ei tarkista niitä mitenkään – NULL-arvon
  lisääminen `NOT NULL`-sarakkeeseen onnistuu ilman virhettä. `UNIQUE`
  hyväksytään syntaksissa, mutta sitä ei tallenneta eikä valvota
  mitenkään.
- **`DEFAULT`, `REFERENCES`, `CHECK` ja `CONSTRAINT` -avainsanat eivät ole
  käytössä.** Tokenisoija tunnistaa ne, mutta jäsennin (parser) ei
  hyväksy niitä missään lausekkeessa – niiden kirjoittaminen SQL:ään
  aiheuttaa jäsennysvirheen.
- **`IS NULL`, `IS NOT NULL` ja `LIKE` eivät toimi.** Avainsanat `IS` ja
  `LIKE` on tokenisoitu, mutta jäsennin ei tue niitä yhdessäkään
  lausekkeessa – käyttöä yritettäessä tulee jäsennysvirhe.
- **Laskutoimitukset (`+`, `-`, `*`, `/`) eivät toimi lausekkeissa.**
  Moottori tukee vain vertailu- ja loogisia operaattoreita (`=`, `<>`,
  `<`, `>`, `<=`, `>=`, `AND`, `OR`, `NOT`) – esim. `SELECT salary + 100
  FROM t` tai `UPDATE t SET val = val + 1` EIVÄT tee mitä odottaisit:
  jäsennys joko epäonnistuu tai laskutoimituksen jälkimmäinen osa
  hiljaisesti katoaa. Käytä valmiiksi laskettuja literaaliarvoja.
- **Sarakkeen jättäminen `INSERT`-listasta pois antaa nolla-arvon, ei
  NULL:ia.** Jos haluat NULL-arvon, kirjoita se eksplisiittisesti.
- **Ei automaattista perumista virheen jälkeen kesken usean rivin
  operaation.** Jos lause epäonnistuu kesken usean rivin päivityksen,
  REPL ei peru jo tehtyjä rivimuutoksia automaattisesti implisiittisen
  transaktion sisällä – käytä tarvittaessa eksplisiittistä
  `BEGIN`/`ROLLBACK`-paria.
- **Indeksit tukevat vain `INTEGER`/`BIGINT`-avaimia.** `CREATE INDEX`
  VARCHAR- tai DOUBLE-sarakkeelle ei toimi.
- **Ei `RIGHT JOIN`-, `FULL OUTER JOIN`- eikä `CROSS JOIN`-tukea.** Vain
  `[INNER] JOIN ... ON ...` ja `LEFT [OUTER] JOIN ... ON ...` ovat
  käytössä; `RIGHT JOIN` saadaan aikaan kirjoittamalla taulut toisin
  päin ja käyttämällä `LEFT JOIN`:ia.
