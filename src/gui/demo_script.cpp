/**
 * @file demo_script.cpp
 * @brief Implementation of build_demo_script() (see demo_script.hpp for the
 *        full contract).
 *
 * Every statement below is copied verbatim from docs/kayttoohje.md's
 * already-verified-working examples (same employees/departments tables,
 * same sample data, same queries) - see this file's own header docs and
 * demo_script.hpp's file-level docs for why this duplication is
 * intentional rather than a shared constant: keeping the GUI demo and the
 * written guide in sync is a manual "check both" discipline, not an
 * automated one.
 */

#include "gui/demo_script.hpp"

namespace minidb {

std::vector<DemoStep> build_demo_script() {
    std::vector<DemoStep> steps;

    steps.push_back(DemoStep{
        "Taulujen luonti",
        "Luodaan kaksi taulua: employees (tyontekijat) ja departments "
        "(osastot). employees-taulun dept_id-sarake viittaa loogisesti "
        "departments-tauluun, mutta viittausta ei valvota - kyse on vain "
        "tavallisesta INTEGER-sarakkeesta.",
        {
            "CREATE TABLE employees (id INTEGER PRIMARY KEY, name VARCHAR(30), dept_id INTEGER, salary DOUBLE)",
            "CREATE TABLE departments (id INTEGER PRIMARY KEY, name VARCHAR(30))",
        },
    });

    steps.push_back(DemoStep{
        "Rivien lisays",
        "Lisataan kaksi osastoa ja nelja tyontekijaa. Daven dept_id on 99, "
        "joka ei tasmaa kumpaankaan osastoon - tata kaytetaan myohemmin "
        "LEFT JOIN -esimerkissa havainnollistamaan NULL-arvon syntymista.",
        {
            "INSERT INTO departments VALUES (1, 'Engineering')",
            "INSERT INTO departments VALUES (2, 'Sales')",
            "INSERT INTO employees VALUES (1, 'Alice', 1, 3500.0)",
            "INSERT INTO employees VALUES (2, 'Bob', 1, 3200.0)",
            "INSERT INTO employees VALUES (3, 'Carol', 2, 2800.0)",
            "INSERT INTO employees VALUES (4, 'Dave', 99, 2600.0)",
        },
    });

    steps.push_back(DemoStep{
        "SELECT, WHERE, ORDER BY, LIMIT",
        "Peruskysely tukee WHERE-suodatusta, ORDER BY ... ASC|DESC "
        "-lajittelua ja LIMIT n -rajausta. Ensimmainen kysely nayttaa "
        "yli 3000 euroa ansaitsevat palkkajarjestyksessa, toinen kaksi "
        "parhaiten palkattua nimea.",
        {
            "SELECT name, salary FROM employees WHERE salary > 3000 ORDER BY salary DESC",
            "SELECT name FROM employees ORDER BY salary DESC LIMIT 2",
        },
    });

    steps.push_back(DemoStep{
        "INNER JOIN",
        "JOIN ... ON yhdistaa rivit, joille loytyy tasmaava pari "
        "molemmista tauluista. Taulualias (esim. 'e' ja 'd') kirjoitetaan "
        "suoraan taulun nimen jalkeen, ja sarakkeet tasmennetaan muodossa "
        "alias.sarake. Daven rivi ei nay tuloksessa, koska dept_id 99 ei "
        "tasmaa mihinkaan osastoon.",
        {
            "SELECT e.name, d.name FROM employees e JOIN departments d ON e.dept_id = d.id",
        },
    });

    steps.push_back(DemoStep{
        "LEFT OUTER JOIN",
        "LEFT JOIN pitaa mukana myos vasemman taulun rivit, joille ei "
        "loydy tasmaavaa paria - oikean puolen sarakkeet ovat talloin "
        "NULL. Tulos sisaltaa rivin 'Dave NULL', jossa NULL-arvo tulee "
        "oikein nakyviin kyselytuloksessa.",
        {
            "SELECT e.name, d.name FROM employees e LEFT JOIN departments d ON e.dept_id = d.id",
        },
    });

    steps.push_back(DemoStep{
        "GROUP BY, HAVING ja aggregaattifunktiot",
        "Tuetut aggregaattifunktiot ovat COUNT(*), COUNT(expr), SUM, AVG, "
        "MIN ja MAX. GROUP BY ryhmittelee rivit, ja HAVING suodattaa "
        "ryhmia (toisin kuin WHERE, HAVING saa sisaltaa "
        "aggregaattikutsuja).",
        {
            "SELECT dept_id, COUNT(*), AVG(salary) FROM employees GROUP BY dept_id HAVING COUNT(*) > 1",
            "SELECT COUNT(*), SUM(salary), AVG(salary), MIN(salary), MAX(salary) FROM employees",
        },
    });

    steps.push_back(DemoStep{
        "UPDATE",
        "UPDATE paivittaa rivien arvoja. WHERE on valinnainen - jos se "
        "jatetaan pois, paivitys koskee kaikkia riveja. Tassa Alicen "
        "palkka nostetaan 3600.0:aan.",
        {
            "UPDATE employees SET salary = 3600.0 WHERE name = 'Alice'",
        },
    });

    steps.push_back(DemoStep{
        "DELETE",
        "DELETE poistaa riveja. WHERE on valinnainen - jos se jatetaan "
        "pois, koko taulun sisalto poistetaan. Tassa poistetaan Daven "
        "rivi, jonka dept_id ei tasmaa mihinkaan osastoon.",
        {
            "DELETE FROM employees WHERE name = 'Dave'",
        },
    });

    steps.push_back(DemoStep{
        "Transaktio: BEGIN / INSERT / ROLLBACK",
        "MiniDB tukee oikeita ACID-transaktioita lokitiedoston (WAL) "
        "kautta. BEGIN avaa transaktion ja ROLLBACK peruu kaikki sen "
        "aikana tehdyt muutokset. Talla Marketing-osastoa ei jaa pysyvasti "
        "tauluun: INSERT 'onnistuu' nakyvasti, mutta seuraava SELECT ei "
        "silti sisalla sita rivia, koska ROLLBACK perui sen.",
        {
            "BEGIN",
            "INSERT INTO departments VALUES (3, 'Marketing')",
            "ROLLBACK",
            "SELECT * FROM departments",
        },
    });

    steps.push_back(DemoStep{
        "CREATE INDEX",
        "CREATE INDEX luo B-puu-indeksin yhdelle sarakkeelle. Tama "
        "nopeuttaa tasmayshakuja (WHERE sarake = arvo) tuolla "
        "sarakkeella. Vain INTEGER/BIGINT-tyyppiset sarakkeet voidaan "
        "indeksoida.",
        {
            "CREATE INDEX idx_emp_id ON employees (id)",
        },
    });

    return steps;
}

}  // namespace minidb
