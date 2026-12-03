#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include "storage/builder.hpp"
#include "storage/snapshot.hpp"
#include "stratum/database.hpp"
#include "test_support.hpp"

namespace stratum {
namespace {

using test::expect_error;
using Rows = std::vector<std::vector<Value>>;

Value integer(std::int64_t number) { return number; }
Value text(const char* characters) { return std::string(characters); }
constexpr auto yes = Boolean::true_value;
constexpr auto no = Boolean::false_value;
const Value null{};

void populate(Database& database) {
    (void)database.execute(
        "CREATE TABLE items (id INT64 NOT NULL, category TEXT, price DOUBLE, active BOOLEAN)");
    (void)database.execute("INSERT INTO items VALUES "
                           "(1,'a',10,true),(2,'b',20,false),(3,'a',30,NULL),"
                           "(4,NULL,NULL,true),(5,'a',10,true)");
}

class TempDirectory {
  public:
    TempDirectory() {
        for (int attempt = 0; attempt < 16; ++attempt) {
            const auto time = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = std::filesystem::temp_directory_path() /
                    ("stratum-test-" + std::to_string(time) + "-" + std::to_string(attempt));
            if (std::filesystem::create_directory(path_))
                return;
        }
        throw std::runtime_error("could not create test directory");
    }

    ~TempDirectory() {
        std::error_code unused;
        std::filesystem::remove_all(path_, unused);
    }

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

  private:
    std::filesystem::path path_;
};

TEST(Database, FiltersWithNullLogicAndBindsExpressions) {
    Database database;
    populate(database);
    const auto result =
        database.execute("SELECT id, category, price * 2 AS adjusted, NOT active AS disabled "
                         "FROM items WHERE (price BETWEEN 10 AND 30 AND id IN (1, 3, NULL)) "
                         "OR category IS NULL ORDER BY adjusted DESC NULLS LAST");
    ASSERT_EQ(result.columns.size(), 4U);
    EXPECT_EQ(result.columns[2].name, "adjusted");
    EXPECT_EQ(result.columns[2].type, DataType::double_precision);
    EXPECT_EQ(result.rows, (Rows{{integer(3), text("a"), 60.0, null},
                                 {integer(1), text("a"), 20.0, no},
                                 {integer(4), null, null, no}}));

    const auto logic = database.execute(
        "SELECT false AND NULL, true OR NULL, true AND NULL, NOT NULL, "
        "1 NOT IN (2, NULL), NULL BETWEEN 0 AND 1, lower('HELLO'), 'It''s' || ' ready'");
    EXPECT_EQ(logic.rows,
              (Rows{{no, yes, null, null, null, null, text("hello"), text("It's ready")}}));

    const auto cast = database.execute(
        "/* comment */ SELECT CASE WHEN true THEN CAST('42' AS BIGINT) ELSE 1/0 END, "
        "CAST(-2.75 AS INT64), COALESCE(NULL, 'done'), 'table' LIKE 't_ble'; -- end");
    EXPECT_EQ(cast.rows, (Rows{{integer(42), integer(-2), text("done"), yes}}));
}

TEST(Database, GroupsSortsAndDeduplicates) {
    Database database;
    populate(database);
    const auto grouped =
        database.execute("SELECT category, COUNT(*) AS n, COUNT(price), COUNT(DISTINCT price), "
                         "SUM(price), AVG(price), MIN(price), MAX(price) FROM items "
                         "GROUP BY category HAVING COUNT(*) >= 1 ORDER BY n DESC, 1 NULLS LAST");
    ASSERT_EQ(grouped.rows.size(), 3U);
    EXPECT_EQ(grouped.rows[0], (std::vector<Value>{text("a"), integer(3), integer(3), integer(2),
                                                   50.0, 50.0 / 3.0, 10.0, 30.0}));
    EXPECT_EQ(grouped.rows[1], (std::vector<Value>{text("b"), integer(1), integer(1), integer(1),
                                                   20.0, 20.0, 20.0, 20.0}));
    EXPECT_EQ(grouped.rows[2], (std::vector<Value>{null, integer(1), integer(0), integer(0), null,
                                                   null, null, null}));
    EXPECT_EQ(
        database.execute("SELECT DISTINCT category FROM items ORDER BY category NULLS FIRST").rows,
        (Rows{{null}, {text("a")}, {text("b")}}));
    EXPECT_EQ(database
                  .execute("SELECT UPPER(category) AS c FROM items GROUP BY UPPER(category) "
                           "HAVING COUNT(*) > 1 ORDER BY c")
                  .rows,
              (Rows{{text("A")}}));
    EXPECT_EQ(
        database.execute("SELECT COUNT(*), SUM(price), AVG(price) FROM items WHERE false").rows,
        (Rows{{integer(0), null, null}}));
}

TEST(Database, UsesStableBoundedOrderingAndStopsUnorderedScans) {
    Database database;
    populate(database);
    const auto ordered =
        database.execute("SELECT id FROM items ORDER BY price ASC LIMIT 3 OFFSET 1");
    EXPECT_EQ(ordered.rows, (Rows{{integer(5)}, {integer(2)}, {integer(3)}}));
    EXPECT_EQ(ordered.metrics.rows_scanned, 5U);

    auto capped = database.execute("SELECT id FROM items OFFSET 1", {.max_rows = 2});
    EXPECT_EQ(capped.rows, (Rows{{integer(2)}, {integer(3)}}));
    EXPECT_EQ(capped.metrics.rows_scanned, 4U);
    EXPECT_TRUE(capped.truncated);
    capped = database.execute(
        "SELECT id FROM items ORDER BY price DESC NULLS FIRST LIMIT 3 OFFSET 1", {.max_rows = 1});
    EXPECT_EQ(capped.rows, (Rows{{integer(3)}}));
    EXPECT_TRUE(capped.truncated);
    EXPECT_FALSE(database.execute("SELECT id FROM items LIMIT 2", {.max_rows = 2}).truncated);
    EXPECT_EQ(database.execute("SELECT id FROM items LIMIT 0").metrics.rows_scanned, 0U);
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM items").metrics.rows_scanned, 0U);
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM items").rows, (Rows{{integer(5)}}));
}

TEST(Database, JoinsNullsAndManyToManyKeysCorrectly) {
    Database database;
    (void)database.execute("CREATE TABLE t (id INT64, label TEXT)");
    (void)database.execute("CREATE TABLE u (id DOUBLE, tag TEXT)");
    (void)database.execute("INSERT INTO t VALUES (1,'one'),(2,'two'),(NULL,'missing'),"
                           "(9007199254740993,'large')");
    (void)database.execute("INSERT INTO u VALUES (1,'a'),(1,'b'),(3,'c'),(NULL,'d'),"
                           "(9007199254740992.0,'rounded')");
    const auto joined = database.execute("SELECT t.label, u.tag FROM t LEFT JOIN u ON t.id=u.id "
                                         "ORDER BY 1, 2");
    EXPECT_EQ(joined.rows, (Rows{{text("large"), null},
                                 {text("missing"), null},
                                 {text("one"), text("a")},
                                 {text("one"), text("b")},
                                 {text("two"), null}}));
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM t JOIN u ON t.id=u.id").rows,
              (Rows{{integer(2)}}));
    EXPECT_EQ(database.execute("SELECT t.label, u.tag FROM t JOIN u ON t.id + 2 = u.id").rows,
              (Rows{{text("one"), text("c")}}));
    const auto plan = database.execute("EXPLAIN SELECT t.label FROM t JOIN u ON t.id=u.id");
    ASSERT_GE(plan.rows.size(), 2U);
    EXPECT_NE(std::get<std::string>(plan.rows[1][0]).find("hash join"), std::string::npos);
    EXPECT_EQ(plan.metrics.rows_scanned, 0U);
    expect_error([&] { (void)database.execute("SELECT id FROM t JOIN u ON t.id=u.id"); },
                 ErrorCode::sql_semantic, "ambiguous");
}

TEST(Database, CreatesAndChangesTablesAsSingleStatements) {
    Database database;
    populate(database);
    const auto created =
        database.execute("CREATE TABLE cheap AS SELECT id, price FROM items WHERE price < 15");
    EXPECT_EQ(created.affected_rows, 2U);
    EXPECT_EQ(
        database.execute("INSERT INTO cheap SELECT id, price FROM items WHERE id=2").affected_rows,
        1U);
    EXPECT_EQ(database.execute("UPDATE cheap SET id=2*id, price=CAST(id AS DOUBLE) WHERE id=1")
                  .affected_rows,
              1U);
    EXPECT_EQ(database.execute("SELECT * FROM cheap ORDER BY price").rows,
              (Rows{{integer(2), 1.0}, {integer(5), 10.0}, {integer(2), 20.0}}));
    EXPECT_EQ(database.execute("DELETE FROM cheap WHERE price=20").affected_rows, 1U);
    EXPECT_EQ(database.execute("INSERT INTO cheap (id) VALUES (9)").affected_rows, 1U);
    EXPECT_EQ(database.execute("SELECT price FROM cheap WHERE id=9").rows, (Rows{{null}}));
    expect_error(
        [&] {
            (void)database.execute("INSERT INTO items VALUES (6,'ok',7,true),(NULL,'bad',7,true)");
        },
        ErrorCode::constraint, "does not allow NULL");
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM items").rows, (Rows{{integer(5)}}));
    (void)database.execute("DROP TABLE IF EXISTS cheap");
    EXPECT_EQ(database.execute("SHOW TABLES").rows, (Rows{{text("items")}}));
}

TEST(Database, RejectsInvalidQueriesAndCheckedNumericOverflow) {
    Database database;
    populate(database);
    for (const auto* sql : {"SELECT; SELECT 1", "SELECT 1; SELECT 2", "SELECT ((1)",
                            "SELECT 'unclosed", "SELECT 1e+", "CREATE TABLE missing"}) {
        SCOPED_TRACE(sql);
        expect_error([&] { (void)database.execute(sql); }, ErrorCode::sql_syntax, "SQL at byte");
    }
    for (const auto* sql : {"SELECT unknown FROM items", "SELECT id, SUM(price) FROM items",
                            "SELECT count(sum(id)) FROM items", "SELECT id FROM items WHERE 1",
                            "SELECT DISTINCT id FROM items ORDER BY price", "SELECT like('x')"}) {
        SCOPED_TRACE(sql);
        expect_error([&] { (void)database.execute(sql); }, ErrorCode::sql_semantic);
    }
    for (const auto* sql :
         {"SELECT 9223372036854775807 + 1", "SELECT 1/0", "SELECT -9223372036854775808 / (-1)",
          "SELECT ABS(-9223372036854775808)", "SELECT -2 * 9223372036854775807"}) {
        SCOPED_TRACE(sql);
        expect_error([&] { (void)database.execute(sql); }, ErrorCode::arithmetic);
    }
    EXPECT_EQ(database
                  .execute("SELECT 9223372036854775807 < 9223372036854775808.0, "
                           "-9223372036854775808 % -1, false AND 1/0=7")
                  .rows,
              (Rows{{yes, integer(0), no}}));
}

TEST(Database, PersistsNullBitmapsAndChangesAcrossHandles) {
    const TempDirectory temp;
    const auto db_path = temp.path() / "data";
    {
        Database database(db_path);
        (void)database.execute("CREATE TABLE flags (n INT64 NOT NULL, flag BOOLEAN, note TEXT)");
        (void)database.execute(
            "INSERT INTO flags (n, flag) VALUES "
            "(1,true),(2,true),(3,false),(4,true),(5,true),(6,false),(7,true),(8,true),"
            "(9,NULL),(10,false),(11,NULL)");
    }
    Database first(db_path);
    Database second(db_path);
    EXPECT_EQ(first.execute("SELECT n FROM flags WHERE flag IS NULL ORDER BY n").rows,
              (Rows{{integer(9)}, {integer(11)}}));
    EXPECT_EQ(first.execute("DESCRIBE flags").rows[0],
              (std::vector<Value>{text("n"), text("int64"), no}));
    EXPECT_EQ(second.execute("UPDATE flags SET note='seen', flag=false WHERE n=9").affected_rows,
              1U);
    EXPECT_EQ(first.execute("SELECT note, flag FROM flags WHERE n=9").rows,
              (Rows{{text("seen"), no}}));
    EXPECT_EQ(
        second.execute("INSERT INTO flags (n, flag) VALUES (12,true),(13,NULL)").affected_rows, 2U);
    EXPECT_EQ(first.execute("SELECT n FROM flags WHERE flag IS NULL ORDER BY n").rows,
              (Rows{{integer(11)}, {integer(13)}}));
}

TEST(Database, PreservesDataOnFailedStatementsAndDetectsBrokenFiles) {
    const TempDirectory temp;
    const auto db_path = temp.path() / "data";
    Database database(db_path);
    populate(database);
    expect_error(
        [&] { (void)database.execute("UPDATE items SET id=CASE WHEN id=2 THEN NULL ELSE 99 END"); },
        ErrorCode::constraint);
    EXPECT_EQ(database.execute("SELECT id FROM items ORDER BY id LIMIT 2").rows,
              (Rows{{integer(1)}, {integer(2)}}));
    const auto lock_path = db_path / ".stratum-write";
    ASSERT_TRUE(std::filesystem::create_directory(lock_path));
    expect_error([&] { (void)database.execute("DELETE FROM items"); }, ErrorCode::database_busy);
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM items").rows, (Rows{{integer(5)}}));
    ASSERT_TRUE(std::filesystem::remove(lock_path));
    std::filesystem::resize_file(db_path / "items.stbl", 26);
    expect_error([&] { (void)database.execute("SELECT * FROM items"); },
                 ErrorCode::database_format);
}

TEST(Database, ImportsTypesConservativelyAndRequiresExplicitReplacement) {
    const TempDirectory temp;
    const auto input = temp.path() / "input.csv";
    std::ofstream(input) << "id,amt,active,zip,big,mixed,blank\n"
                            "1,12.00,true,012,9223372036854775807,9007199254740993,\n"
                            "2,,false,013,9223372036854775807,1.5,\n";
    Database database;
    EXPECT_EQ(database.import_csv("data", input), 2U);
    const auto loaded = database.execute("SELECT * FROM data WHERE id=2");
    EXPECT_EQ(loaded.rows,
              (Rows{{integer(2), null, no, text("013"),
                     integer(std::numeric_limits<std::int64_t>::max()), text("1.5"), text("")}}));
    expect_error([&] { (void)database.import_csv("data", input); }, ErrorCode::sql_semantic,
                 "already exists");
    ImportOptions options;
    options.replace = true;
    options.all_text = true;
    EXPECT_EQ(database.import_csv("data", input, options), 2U);
    EXPECT_EQ(database.execute("SELECT id, amt FROM data LIMIT 1").rows,
              (Rows{{text("1"), text("12.00")}}));
    expect_error([&] { (void)database.import_csv("../escape", input); }, ErrorCode::sql_semantic);
}

TEST(Database, ResolvesAndReusesStatementLocalRelations) {
    Database database;
    populate(database);
    const auto joined = database.execute("WITH q(n) AS (SELECT id FROM items WHERE id<3) "
                                         "SELECT a.n, b.n FROM q a JOIN q b ON a.n=b.n ORDER BY 1");
    EXPECT_EQ(joined.rows, (Rows{{integer(1), integer(1)}, {integer(2), integer(2)}}));
    // Five source visits, then two index entries, two left rows, and two probes.
    EXPECT_EQ(joined.metrics.rows_scanned, 11U);
    EXPECT_EQ(database
                  .execute("WITH stage AS (SELECT price FROM items WHERE id=2), "
                           "twice AS (SELECT price * 2 AS total FROM stage) "
                           "SELECT v.total FROM (SELECT * FROM twice) AS v")
                  .rows,
              (Rows{{40.0}}));
    EXPECT_EQ(
        database.execute("WITH items AS (SELECT id FROM items WHERE id=3) SELECT id FROM items")
            .rows,
        (Rows{{integer(3)}}));
    EXPECT_EQ(database.execute("WITH unused AS (SELECT 1/0 AS error) SELECT 41 AS answer").rows,
              (Rows{{integer(41)}}));
    EXPECT_EQ(database.execute("SELECT a.* FROM (SELECT 1 AS x, 2 AS x) a").rows,
              (Rows{{integer(1), integer(2)}}));
    expect_error([&] { (void)database.execute("SELECT x FROM (SELECT 1 AS x, 2 AS x) a"); },
                 ErrorCode::sql_semantic, "ambiguous");
    expect_error([&] { (void)database.execute("SELECT * FROM (SELECT 1)"); }, ErrorCode::sql_syntax,
                 "requires an alias");
    expect_error([&] { (void)database.execute("WITH RECURSIVE q AS (SELECT 1) SELECT * FROM q"); },
                 ErrorCode::sql_syntax, "RECURSIVE");
    expect_error([&] { (void)database.execute("WITH q(x,y) AS (SELECT 1) SELECT * FROM q"); },
                 ErrorCode::sql_semantic, "column list width");
    EXPECT_EQ(database.execute("SHOW TABLES").rows, (Rows{{text("items")}}));
}

TEST(Database, LimitsScansAcrossStatementsAndKeepsChangesAtomic) {
    Database database;
    populate(database);
    const QueryOptions budget{.max_scan_rows = 5};
    EXPECT_EQ(database.execute("SELECT id FROM items ORDER BY id", budget).rows.size(), 5U);
    expect_error(
        [&] {
            (void)database.execute("WITH q AS (SELECT id FROM items) SELECT id FROM q", budget);
        },
        ErrorCode::resource_limit, "row scan limit");
    expect_error(
        [&] {
            (void)database.execute(
                "CREATE TABLE out AS WITH q AS (SELECT * FROM items) SELECT * FROM q", budget);
        },
        ErrorCode::resource_limit);
    EXPECT_EQ(database.execute("SHOW TABLES").rows, (Rows{{text("items")}}));
    (void)database.execute(
        "CREATE TABLE chosen AS WITH q AS (SELECT id FROM items LIMIT 2) SELECT * FROM q");
    EXPECT_EQ(
        database
            .execute(
                "INSERT INTO chosen WITH q AS (SELECT id FROM items WHERE id=3) SELECT * FROM q",
                {.max_rows = 0})
            .affected_rows,
        1U);
    expect_error([&] { (void)database.execute("UPDATE chosen SET id=0", {.max_scan_rows = 2}); },
                 ErrorCode::resource_limit);
    EXPECT_EQ(database.execute("SELECT id FROM chosen ORDER BY id").rows,
              (Rows{{integer(1)}, {integer(2)}, {integer(3)}}));
}

TEST(Database, ReadsOnlyNeededPayloadsAndExplainsWithoutPayload) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    const auto input = temp.path() / "wide.csv";
    {
        std::ofstream csv(input);
        csv << "id,payload,amount\n";
        const std::string payload(8192, 'x');
        for (int index = 0; index < 32; ++index) {
            csv << index << ',' << payload << ',' << index * 2 << '\n';
        }
    }
    Database database(path);
    ASSERT_EQ(database.import_csv("wide", input), 32U);
    const auto count = database.execute("SELECT COUNT(*) FROM wide");
    const auto filtered = database.execute("SELECT SUM(amount) FROM wide WHERE id>=29");
    const auto full = database.execute("SELECT * FROM wide LIMIT 1");
    EXPECT_EQ(filtered.rows, (Rows{{integer(180)}}));
    EXPECT_GT(filtered.metrics.storage_bytes_read,
              count.metrics.storage_bytes_read + 32U * 8U * 2U);
    EXPECT_EQ(full.metrics.storage_bytes_read - count.metrics.storage_bytes_read,
              std::filesystem::file_size(
                  std::filesystem::directory_iterator(path / ".stratum-segments")->path()));
    EXPECT_LT(filtered.metrics.storage_bytes_read, full.metrics.storage_bytes_read / 100);
    const auto plan =
        database.execute("EXPLAIN WITH q AS (SELECT amount/0 AS n FROM wide) SELECT n FROM q");
    ASSERT_GE(plan.rows.size(), 2U);
    EXPECT_EQ(plan.rows[0][0], text("Materialize q"));
    EXPECT_NE(std::get<std::string>(plan.rows[1][0]).find("1/3 columns"), std::string::npos);
    EXPECT_EQ(plan.metrics.rows_scanned, 0U);
    EXPECT_EQ(plan.metrics.storage_bytes_read, count.metrics.storage_bytes_read);
}

TEST(Database, ReadsVersionOneSnapshotsAndRewritesThemOnMutation) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    Database database(path);
    const auto file = path / "legacy.stbl";
    {
        std::ofstream output(file, std::ios::binary);
        const auto integer_le = [&](std::uint64_t number) {
            for (int byte = 0; byte < 8; ++byte) {
                output.put(static_cast<char>(number & 0xFF));
                number >>= 8;
            }
        };
        const auto string_le = [&](std::string_view value) {
            integer_le(value.size());
            output << value;
        };
        output << "STRATUM";
        output.put(1);
        integer_le(1); // rows
        integer_le(2); // columns
        string_le("text");
        output.put(3); // text
        output.put(1); // nullable
        string_le("id");
        output.put(0); // int64
        output.put(1);
        string_le("legacy row");
        integer_le(42);
    }
    const auto old_query = database.execute("SELECT id FROM legacy");
    EXPECT_EQ(old_query.rows, (Rows{{integer(42)}}));
    EXPECT_EQ(old_query.metrics.storage_bytes_read, std::filesystem::file_size(file));
    EXPECT_EQ(database.execute("UPDATE legacy SET id=id+1").affected_rows, 1U);
    EXPECT_EQ(database.execute("SELECT id FROM legacy").rows, (Rows{{integer(43)}}));
    std::ifstream new_file(file, std::ios::binary);
    std::string signature;
    std::getline(new_file, signature);
    EXPECT_EQ(signature, "STRATUM SEGMENTS 1");
    EXPECT_FALSE(database.migrate("legacy"));
}

void ordered_csv(const std::filesystem::path& path, int first, int end) {
    std::ofstream out(path);
    out << "id,amount,tag\n";
    for (auto number = first; number < end; ++number)
        out << number << ',' << number % 11 << ",label" << number % 3 << '\n';
}

std::vector<std::filesystem::path> blocks(const std::filesystem::path& root) {
    std::vector<std::filesystem::path> result;
    for (const auto& entry : std::filesystem::directory_iterator(root / ".stratum-segments"))
        result.push_back(entry.path());
    std::ranges::sort(result);
    return result;
}

TEST(Database, AppendsPrunesBlocksAndCountsInParallel) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    const auto csv = temp.path() / "input.csv";
    ordered_csv(csv, 0, 9000);
    Database database(path);
    ASSERT_EQ(database.import_csv("events", csv), 9000U);
    const auto first = blocks(path);
    ASSERT_EQ(first.size(), 3U);
    ordered_csv(csv, 9000, 14000);
    ASSERT_EQ(database.import_csv("events", csv, {.schema = std::nullopt, .append = true}), 5000U);
    const auto after = blocks(path);
    ASSERT_EQ(after.size(), 5U);
    EXPECT_TRUE(std::ranges::includes(after, first));

    const auto all = database.execute("SELECT COUNT(*) FROM events WHERE id >= 0");
    const auto filtered = database.execute(
        "SELECT COUNT(*) FROM events WHERE 10000 <= id AND id < 13500", {.threads = 4});
    EXPECT_EQ(filtered.rows, (Rows{{integer(3500)}}));
    EXPECT_EQ(filtered.metrics.blocks_skipped, 3U);
    EXPECT_EQ(filtered.metrics.rows_scanned, 5000U);
    EXPECT_EQ(filtered.metrics.scan_workers, 2U);
    EXPECT_LT(filtered.metrics.storage_bytes_read, all.metrics.storage_bytes_read);
    EXPECT_EQ(
        database.execute("SELECT COUNT(*) FROM events WHERE id >= 14000", {.max_scan_rows = 0})
            .rows,
        (Rows{{integer(0)}}));
    expect_error(
        [&] {
            (void)database.execute("SELECT COUNT(*) FROM events WHERE id >= 0",
                                   {.max_scan_rows = 4096, .threads = 4});
        },
        ErrorCode::resource_limit);

    ordered_csv(csv, 14000, 19000);
    {
        std::ofstream out(csv, std::ios::app);
        out << "broken,0,text\n";
    }
    expect_error(
        [&] { (void)database.import_csv("events", csv, {.schema = std::nullopt, .append = true}); },
        ErrorCode::invalid_value);
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM events").rows, (Rows{{integer(14000)}}));
}

TEST(Database, MigratesVersionTwoAndVerifiesBackupAndCorruption) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    const auto destination = temp.path() / "backup";
    Database database(path);
    detail::TableBuilder builder(Schema({{"id", DataType::int64}, {"note", DataType::string}}));
    builder.append(std::vector<Value>{integer(42), text("valid")});
    detail::write_table(path / "legacy.stbl", std::move(builder).finish());
    EXPECT_EQ(database.execute("SELECT id FROM legacy").rows, (Rows{{integer(42)}}));
    ASSERT_TRUE(database.migrate("legacy"));
    EXPECT_FALSE(database.migrate("legacy"));
    database.verify();
    database.backup(destination);
    Database restored(destination);
    restored.verify();
    EXPECT_EQ(restored.execute("SELECT * FROM legacy").rows, (Rows{{integer(42), text("valid")}}));
    expect_error([&] { database.backup(destination); }, ErrorCode::database_io);

    const auto segment = blocks(path).front();
    {
        std::fstream file(segment, std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(-1, std::ios::end);
        file.put(1);
    }
    EXPECT_EQ(database.execute("SELECT id FROM legacy").rows, (Rows{{integer(42)}}));
    expect_error([&] { (void)database.execute("SELECT note FROM legacy"); },
                 ErrorCode::database_format, "checksum");
    expect_error([&] { database.verify(); }, ErrorCode::database_format, "checksum");
    const auto bad_backup = temp.path() / "bad-backup";
    expect_error([&] { database.backup(bad_backup); }, ErrorCode::database_format, "checksum");
    EXPECT_FALSE(std::filesystem::exists(bad_backup));
    EXPECT_EQ(restored.execute("SELECT note FROM legacy").rows, (Rows{{text("valid")}}));
}

TEST(Database, SpillsStableSortsAndHashJoinsWithinQueryBudgets) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    const auto csv = temp.path() / "input.csv";
    ordered_csv(csv, 0, 10001);
    Database database(path);
    ASSERT_EQ(database.import_csv("events", csv), 10001U);
    (void)database.execute("CREATE TABLE lookup (id INT64)");
    (void)database.execute("INSERT INTO lookup VALUES (10),(9999),(NULL),(11000)");
    const QueryOptions budget{.max_memory_bytes = 384U * 1024U,
                              .max_temp_bytes = 16U * 1024U * 1024U,
                              .temp_directory = temp.path() / "scratch"};
    const auto sorted = "SELECT id, amount FROM events ORDER BY amount DESC LIMIT 20 OFFSET 4500";
    const auto spilled = database.execute(sorted, budget);
    EXPECT_EQ(spilled.rows, database.execute(sorted).rows);
    EXPECT_GT(spilled.metrics.spill_bytes_written, 0U);
    const auto top = "SELECT id, amount FROM events ORDER BY amount DESC LIMIT 20";
    const auto bounded = database.execute(top, budget);
    EXPECT_EQ(bounded.rows, database.execute(top).rows);
    EXPECT_EQ(bounded.metrics.spill_bytes_written, 0U);

    auto text_budget = budget;
    text_budget.max_memory_bytes = 768U * 1024U;
    const auto text_order = "SELECT id, tag FROM events ORDER BY tag DESC LIMIT 15 OFFSET 4500";
    const auto text_sorted = database.execute(text_order, text_budget);
    EXPECT_EQ(text_sorted.rows, database.execute(text_order).rows);
    EXPECT_GT(text_sorted.metrics.spill_bytes_written, 0U);

    const auto query =
        "SELECT lookup.id, events.amount FROM lookup LEFT JOIN events ON lookup.id=events.id";
    const auto joined = database.execute(query, budget);
    EXPECT_EQ(joined.rows, database.execute(query).rows);
    EXPECT_GT(joined.metrics.spill_bytes_written, 0U);
    const auto many = "SELECT lookup.id, events.id FROM lookup LEFT JOIN events ON "
                      "lookup.id=events.amount LIMIT 7";
    EXPECT_EQ(database.execute(many, budget).rows, database.execute(many).rows);
    expect_error(
        [&] { (void)database.execute("SELECT id, COUNT(*) FROM events GROUP BY id", budget); },
        ErrorCode::resource_limit, "memory");

    EXPECT_TRUE(std::filesystem::is_empty(budget.temp_directory));

    auto no_scratch = budget;
    no_scratch.max_temp_bytes = 10;
    expect_error([&] { (void)database.execute(sorted, no_scratch); }, ErrorCode::resource_limit,
                 "temporary");
    expect_error([&] { (void)database.execute(query, no_scratch); }, ErrorCode::resource_limit,
                 "temporary");
    auto no_memory = budget;
    no_memory.max_memory_bytes = 100;
    expect_error([&] { (void)database.execute("SELECT SUM(id) FROM events", no_memory); },
                 ErrorCode::resource_limit, "memory");
    EXPECT_TRUE(std::filesystem::is_empty(budget.temp_directory));
}

TEST(Database, PersistsFixedVectorsAndRanksFilteredNeighbors) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    const auto fixture = temp.path() / "vectors.csv";
    {
        Database database(path);
        (void)database.execute(
            "CREATE TABLE documents (id BIGINT, topic TEXT, embedding DOUBLE[3])");
        EXPECT_EQ(database
                      .execute("INSERT INTO documents VALUES (1,'animals',[1,0,0]), "
                               "(2,'animals', array_value(1,1,0)::FLOAT[3]), "
                               "(3,'other',[1,0,0]), (4,'animals',NULL)")
                      .affected_rows,
                  4U);
        std::ofstream out(fixture);
        out << "id,topic,embedding\n5,animals,\"[2,0,0]\"\n";
    }

    Database reopened(path);
    ASSERT_EQ(reopened.import_csv("documents", fixture, {.schema = std::nullopt, .append = true}),
              1U);
    const auto result = reopened.execute(
        "SELECT id, embedding, array_cosine_distance(embedding,[1,0,0]) AS distance "
        "FROM documents WHERE topic='animals' AND embedding IS NOT NULL "
        "ORDER BY distance, id LIMIT 3");
    ASSERT_EQ(result.rows.size(), 3U);
    EXPECT_EQ(result.columns[1].type, DataType::vector);
    EXPECT_EQ(result.rows[0], (std::vector<Value>{integer(1), DenseVector({1, 0, 0}), 0.0}));
    EXPECT_EQ(result.rows[1][0], integer(5));
    EXPECT_EQ(result.rows[2][0], integer(2));
    EXPECT_NEAR(std::get<double>(result.rows[2][2]), 1 - std::sqrt(0.5), 1e-14);
    EXPECT_EQ(reopened.execute("DESCRIBE documents").rows[2][1], text("vector(3)"));

    expect_error([&] { (void)reopened.execute("UPDATE documents SET embedding=[1,0] WHERE id=2"); },
                 ErrorCode::constraint, "dimensions");
    expect_error([&] { (void)reopened.execute("SELECT array_distance([1,0], [1])"); },
                 ErrorCode::invalid_value, "dimensions");
    expect_error([&] { (void)reopened.execute("SELECT CAST('[1,NaN]' AS VECTOR(2))"); },
                 ErrorCode::invalid_value);
    expect_error([&] { (void)reopened.execute("SELECT [1,NULL]"); }, ErrorCode::invalid_value);
    EXPECT_EQ(reopened.execute("SELECT COUNT(*) FROM documents").rows, (Rows{{integer(5)}}));
    reopened.backup(temp.path() / "backup");
    Database restored(temp.path() / "backup");
    EXPECT_EQ(
        restored.execute("SELECT DISTINCT embedding FROM documents ORDER BY embedding").rows.size(),
        4U);
    EXPECT_EQ(restored
                  .execute("SELECT array_distance([3,4],[0,0]), "
                           "array_inner_product([1,2],[3,4]), "
                           "array_negative_inner_product([1,2],[3,4]), "
                           "vector_dims(vector_normalize([3,4])), "
                           "array_cosine_similarity([0,0],[1,0])")
                  .rows,
              (Rows{{5.0, 11.0, -11.0, integer(2), null}}));
}

TEST(Database, SpillsVectorSortAndPreservesTypedCsv) {
    const TempDirectory temp;
    const auto fixture = temp.path() / "embeddings.csv";
    {
        std::ofstream out(fixture);
        out << "id,embedding\n";
        for (int id = 0; id < 650; ++id)
            out << id << ",\"[" << id << ",1,2]\"\n";
    }
    const Schema schema({{"id", DataType::int64}, {"embedding", DataType::vector, true, 3}});
    Database database;
    ASSERT_EQ(database.import_csv("items", fixture, {.schema = schema}), 650U);
    const auto statement = "SELECT CAST(embedding AS TEXT), embedding FROM items "
                           "ORDER BY vector_l2_distance(embedding,[0,1,2]) LIMIT 2 OFFSET 500";
    const auto normal = database.execute(statement);
    const auto spilled = database.execute(
        statement, {.max_memory_bytes = 64U * 1024U, .temp_directory = temp.path() / "scratch"});
    EXPECT_EQ(spilled.rows, normal.rows);
    EXPECT_EQ(spilled.rows[0][0], text("[500,1,2]"));
    EXPECT_GT(spilled.metrics.spill_bytes_written, 0U);
}

TEST(Database, CombinesSetsWithMultiplicityPrecedenceAndOuterLimits) {
    Database database;
    const auto prefix = "WITH a AS (SELECT 1 AS x UNION ALL SELECT 1 UNION ALL SELECT NULL), "
                        "b AS (SELECT 1 AS x UNION ALL SELECT NULL UNION ALL SELECT NULL) ";
    EXPECT_EQ(database
                  .execute(std::string(prefix) +
                           "SELECT x FROM a INTERSECT ALL SELECT x FROM b ORDER BY x")
                  .rows,
              (Rows{{integer(1)}, {null}}));
    EXPECT_EQ(
        database.execute(std::string(prefix) + "SELECT x FROM a EXCEPT ALL SELECT x FROM b").rows,
        (Rows{{integer(1)}}));
    EXPECT_EQ(database
                  .execute(std::string(prefix) +
                           "SELECT x FROM a UNION SELECT x FROM b ORDER BY 1 LIMIT 1 OFFSET 1")
                  .rows,
              (Rows{{null}}));
    EXPECT_EQ(database.execute("SELECT 1 AS x UNION SELECT 2 INTERSECT SELECT 3").rows,
              (Rows{{integer(1)}}));
    EXPECT_TRUE(database.execute("(SELECT 1 AS x UNION SELECT 2) INTERSECT SELECT 3").rows.empty());
    EXPECT_EQ(database.execute("SELECT 1 AS x UNION ALL SELECT 2.5 ORDER BY x DESC").rows,
              (Rows{{2.5}, {1.0}}));
    EXPECT_EQ(database.execute("SELECT [0,1] AS x UNION SELECT [-0.0,1]").rows,
              (Rows{{DenseVector({0, 1})}}));
    EXPECT_EQ(
        database.execute("CREATE TABLE combined AS SELECT 1 AS x UNION ALL SELECT 2").affected_rows,
        2U);
    EXPECT_EQ(database.execute("INSERT INTO combined SELECT 3 UNION SELECT 3").affected_rows, 1U);
    EXPECT_EQ(database.execute("SELECT SUM(x) FROM combined").rows, (Rows{{integer(6)}}));
    expect_error([&] { (void)database.execute("SELECT 1 UNION SELECT 2,3"); },
                 ErrorCode::sql_semantic);
    expect_error([&] { (void)database.execute("SELECT 1 UNION SELECT '2'"); },
                 ErrorCode::sql_semantic);
    const auto plan = database.execute("EXPLAIN SELECT 1 UNION ALL SELECT 2");
    EXPECT_EQ(plan.metrics.rows_scanned, 0U);
    EXPECT_NE(std::ranges::find(plan.rows, std::vector<Value>{text("  Union all")}),
              plan.rows.end());
}

TEST(Database, PreservesUnmatchedRowsInRightAndFullJoins) {
    Database database;
    (void)database.execute(
        "CREATE TABLE a AS SELECT 1 AS id UNION ALL SELECT 2 UNION ALL SELECT NULL");
    (void)database.execute(
        "CREATE TABLE b AS SELECT 2 AS id UNION ALL SELECT 3 UNION ALL SELECT NULL");
    (void)database.execute("CREATE TABLE c AS SELECT 3 AS id UNION ALL SELECT 4");
    EXPECT_EQ(
        database.execute("SELECT a.id,b.id FROM a FULL OUTER JOIN b ON a.id=b.id ORDER BY 1,2")
            .rows,
        (Rows{{integer(1), null},
              {integer(2), integer(2)},
              {null, integer(3)},
              {null, null},
              {null, null}}));
    EXPECT_EQ(database
                  .execute("SELECT a.id,b.id FROM a RIGHT JOIN b ON a.id=b.id "
                           "WHERE a.id IS NULL ORDER BY 2")
                  .rows,
              (Rows{{null, integer(3)}, {null, null}}));
    EXPECT_EQ(database
                  .execute("SELECT a.id,b.id,c.id FROM a FULL JOIN b ON a.id=b.id "
                           "FULL JOIN c ON b.id=c.id ORDER BY 1,2,3 LIMIT 4")
                  .rows,
              (Rows{{integer(1), null, null},
                    {integer(2), integer(2), null},
                    {null, integer(3), integer(3)},
                    {null, null, integer(4)}}));
    EXPECT_EQ(database.execute("SELECT COUNT(*) FROM a CROSS JOIN c").rows, (Rows{{integer(6)}}));
    EXPECT_EQ(database
                  .execute("SELECT b.id FROM (SELECT * FROM a LIMIT 0) a "
                           "RIGHT JOIN b ON a.id < b.id ORDER BY b.id")
                  .rows,
              (Rows{{integer(2)}, {integer(3)}, {null}}));
    const auto spilled =
        database.execute("SELECT a.id,b.id FROM a FULL JOIN b ON a.id=b.id ORDER BY 1,2",
                         {.max_memory_bytes = 16U * 1024U});
    EXPECT_EQ(
        spilled.rows,
        database.execute("SELECT a.id,b.id FROM a FULL JOIN b ON a.id=b.id ORDER BY 1,2").rows);
}

TEST(Database, RanksRowsAndVectorNeighborsWithinPartitions) {
    Database database;
    (void)database.execute(
        "CREATE TABLE sample (id INT64, category TEXT, score INT64, embedding VECTOR(2))");
    (void)database.execute("INSERT INTO sample VALUES (1,'a',20,[1,0]),(2,'a',20,[1,1]),"
                           "(3,'a',10,[0,1]),(4,'b',NULL,[1,0]),(5,'b',5,[0,1])");
    const auto ranks = database.execute(
        "SELECT id, ROW_NUMBER() OVER (PARTITION BY category ORDER BY score DESC, id), "
        "RANK() OVER (PARTITION BY category ORDER BY score DESC NULLS LAST), "
        "DENSE_RANK() OVER (PARTITION BY category ORDER BY score DESC NULLS LAST) "
        "FROM sample ORDER BY id");
    EXPECT_EQ(ranks.rows, (Rows{{integer(1), integer(1), integer(1), integer(1)},
                                {integer(2), integer(2), integer(1), integer(1)},
                                {integer(3), integer(3), integer(3), integer(2)},
                                {integer(4), integer(2), integer(2), integer(2)},
                                {integer(5), integer(1), integer(1), integer(1)}}));
    const auto closest = database.execute(
        "WITH nearest AS (SELECT id, ROW_NUMBER() OVER "
        "(PARTITION BY category ORDER BY array_cosine_distance(embedding,[1,0]), id) AS pos "
        "FROM sample WHERE id>1) SELECT id FROM nearest WHERE pos=1 ORDER BY id");
    EXPECT_EQ(closest.rows, (Rows{{integer(2)}, {integer(4)}}));
    EXPECT_EQ(
        database
            .execute("SELECT id FROM sample ORDER BY ROW_NUMBER() OVER (ORDER BY id DESC) LIMIT 2")
            .rows,
        (Rows{{integer(5)}, {integer(4)}}));
    EXPECT_EQ(database.execute("SELECT ROW_NUMBER() OVER (), RANK() OVER ()").rows,
              (Rows{{integer(1), integer(1)}}));
    EXPECT_TRUE(
        database.execute("SELECT ROW_NUMBER() OVER () FROM sample WHERE id=0").rows.empty());
    expect_error(
        [&] { (void)database.execute("SELECT id FROM sample WHERE ROW_NUMBER() OVER ()=1"); },
        ErrorCode::sql_semantic);
    EXPECT_EQ(database.execute("SELECT ROW_NUMBER() OVER (), SUM(score) FROM sample").rows,
              (Rows{{integer(1), integer(55)}}));
    expect_error(
        [&] {
            (void)database.execute("SELECT ROW_NUMBER() OVER () FROM sample",
                                   {.max_memory_bytes = 24});
        },
        ErrorCode::resource_limit);
}

TEST(Database, EvaluatesScalarExistsAndMembershipSubqueries) {
    Database database;
    (void)database.execute("CREATE TABLE items (id INT64, label TEXT)");
    (void)database.execute("INSERT INTO items VALUES (1,'one'),(2,'two'),(3,NULL)");
    const auto combined = database.execute(
        "WITH selected AS (SELECT id FROM items WHERE id<3) "
        "SELECT id, (SELECT MAX(id) FROM selected), id IN (SELECT id FROM selected) FROM items "
        "WHERE EXISTS (SELECT 1/0 FROM selected) ORDER BY id");
    EXPECT_EQ(combined.rows, (Rows{{integer(1), integer(2), Boolean::true_value},
                                   {integer(2), integer(2), Boolean::true_value},
                                   {integer(3), integer(2), Boolean::false_value}}));
    const auto nulls = database.execute(
        "SELECT (SELECT id FROM items WHERE id<0), "
        "'one' IN (SELECT label FROM items), 'missing' IN (SELECT label FROM items), "
        "NULL IN (SELECT id FROM items WHERE id<0), 9 NOT IN (SELECT id FROM items), "
        "EXISTS (SELECT id,label FROM items LIMIT 0)");
    EXPECT_EQ(nulls.rows, (Rows{{Value{}, Boolean::true_value, Value{}, Boolean::false_value,
                                Boolean::true_value, Boolean::false_value}}));
    EXPECT_EQ(database.execute("SELECT id FROM items WHERE id=(SELECT id FROM items ORDER BY id "
                               "DESC LIMIT 1)").rows, (Rows{{integer(3)}}));
    expect_error([&] { (void)database.execute("SELECT (SELECT id FROM items)"); },
                 ErrorCode::sql_semantic, "more than one row");
    expect_error([&] { (void)database.execute("SELECT (SELECT id,label FROM items)"); },
                 ErrorCode::sql_semantic, "one column");
    expect_error([&] {
        (void)database.execute("SELECT id FROM items WHERE id IN (SELECT id FROM items)",
                               {.max_scan_rows = 5});
    }, ErrorCode::resource_limit, "row scan limit");
    EXPECT_EQ(database.execute("SELECT CASE WHEN 1=0 THEN (SELECT 1/0) ELSE 9 END").rows,
              (Rows{{integer(9)}}));
    const auto correlated = database.execute(
        "SELECT a.id, (SELECT COUNT(*) FROM items b WHERE b.id<=a.id), "
        "EXISTS (SELECT 1 FROM items b WHERE b.id=a.id AND b.label IS NULL), "
        "a.id IN (SELECT b.id FROM items b WHERE b.id<=a.id) FROM items a ORDER BY a.id",
        {.max_memory_bytes = 16384, .threads = 4});
    EXPECT_EQ(correlated.rows, (Rows{{integer(1), integer(1), Boolean::false_value, Boolean::true_value},
                                     {integer(2), integer(2), Boolean::false_value, Boolean::true_value},
                                     {integer(3), integer(3), Boolean::true_value, Boolean::true_value}}));
}

TEST(Database, PublishesTransactionsAcrossTablesAndRefreshesExistingHandles) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    Database writer(path);
    Database reader(path);
    (void)writer.execute_script(
        "CREATE TABLE a (id INT64); CREATE TABLE b (id INT64); "
        "INSERT INTO a VALUES (1); INSERT INTO b VALUES (2)");
    (void)writer.execute("BEGIN TRANSACTION");
    (void)writer.execute("UPDATE a SET id=11");
    (void)writer.execute("UPDATE b SET id=12");
    const std::string read = "SELECT a.id,b.id FROM a CROSS JOIN b";
    EXPECT_EQ(writer.execute(read).rows, (Rows{{integer(11), integer(12)}}));
    EXPECT_EQ(reader.execute(read).rows, (Rows{{integer(1), integer(2)}}));
    expect_error([&] { (void)reader.execute("INSERT INTO a VALUES (9)"); },
                 ErrorCode::database_busy);
    (void)writer.execute("COMMIT");
    EXPECT_EQ(reader.execute(read).rows, (Rows{{integer(11), integer(12)}}));
    {
        Database abandoned(path);
        (void)abandoned.execute("BEGIN");
        (void)abandoned.execute_script("DROP TABLE a; CREATE TABLE c (id INT64);");
        EXPECT_EQ(abandoned.execute("SHOW TABLES").rows,
                  (Rows{{text("b")}, {text("c")}}));
    }
    EXPECT_EQ(writer.execute(read).rows, (Rows{{integer(11), integer(12)}}));
    (void)reader.execute_script("BEGIN; DELETE FROM b; ROLLBACK;");
    (void)reader.execute_script("BEGIN; UPDATE b SET id=22; COMMIT;");
    EXPECT_EQ(writer.execute(read).rows, (Rows{{integer(11), integer(22)}}));
    Database reopened(path);
    reopened.verify();
    reopened.backup(temp.path() / "backup");
    EXPECT_EQ(Database(temp.path() / "backup").execute(read).rows,
              (Rows{{integer(11), integer(22)}}));

    Database memory;
    EXPECT_EQ(memory.execute_script("CREATE TABLE t (label TEXT); BEGIN; INSERT INTO t "
                                    "VALUES ('text;inside'); COMMIT; SELECT label FROM t;").rows,
              (Rows{{text("text;inside")}}));
    (void)memory.execute_script("BEGIN; DELETE FROM t; ROLLBACK;");
    EXPECT_EQ(memory.execute("SELECT label FROM t").rows, (Rows{{text("text;inside")}}));
    expect_error([&] { (void)memory.execute_script("BEGIN; DELETE FROM t;"); },
                 ErrorCode::sql_semantic, "must end");
    EXPECT_EQ(memory.execute("SELECT label FROM t").rows, (Rows{{text("text;inside")}}));
    expect_error([&] { (void)memory.execute("COMMIT"); }, ErrorCode::sql_semantic, "no transaction");
}

TEST(Database, EvaluatesAggregateAndValueWindowsOverFrames) {
    Database database;
    (void)database.execute("CREATE TABLE scores (id INT64, kind TEXT, bucket INT64, score INT64)");
    (void)database.execute("INSERT INTO scores VALUES (1,'a',1,10),(2,'a',1,20),(3,'a',2,NULL),"
                           "(4,'a',3,40),(5,'b',1,NULL),(6,'b',2,5)");
    const auto frames = database.execute(
        "SELECT id, SUM(score) OVER (PARTITION BY kind ORDER BY bucket), "
        "AVG(score) OVER (PARTITION BY kind ORDER BY id ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING), "
        "COUNT(*) OVER (PARTITION BY kind ORDER BY bucket GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW), "
        "COUNT(score) OVER (ORDER BY id ROWS BETWEEN 9 FOLLOWING AND 10 FOLLOWING) "
        "FROM scores ORDER BY id");
    EXPECT_EQ(frames.rows, (Rows{{integer(1), integer(30), 15.0, integer(2), integer(0)},
                                 {integer(2), integer(30), 15.0, integer(2), integer(0)},
                                 {integer(3), integer(30), 30.0, integer(3), integer(0)},
                                 {integer(4), integer(70), 40.0, integer(2), integer(0)},
                                 {integer(5), Value{}, 5.0, integer(1), integer(0)},
                                 {integer(6), integer(5), 5.0, integer(2), integer(0)}}));
    const auto endpoints = database.execute(
        "SELECT MIN(score) OVER (PARTITION BY kind), MAX(score) OVER (PARTITION BY kind), "
        "FIRST_VALUE(score) OVER (PARTITION BY kind ORDER BY id ROWS CURRENT ROW), "
        "LAST_VALUE(score) OVER (PARTITION BY kind ORDER BY id "
        "RANGE BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING) FROM scores ORDER BY id");
    EXPECT_EQ(endpoints.rows, (Rows{{integer(10), integer(40), integer(10), integer(40)},
                                    {integer(10), integer(40), integer(20), integer(40)},
                                    {integer(10), integer(40), Value{}, integer(40)},
                                    {integer(10), integer(40), integer(40), integer(40)},
                                    {integer(5), integer(5), Value{}, integer(5)},
                                    {integer(5), integer(5), integer(5), integer(5)}}));
    const auto grouped = database.execute(
        "SELECT kind, SUM(SUM(score)) OVER (ORDER BY kind) AS running, "
        "RANK() OVER (ORDER BY SUM(score) DESC) AS position FROM scores GROUP BY kind "
        "HAVING COUNT(*)>=2 QUALIFY position<=2 ORDER BY kind");
    EXPECT_EQ(grouped.rows, (Rows{{text("a"), integer(70), integer(1)},
                                  {text("b"), integer(75), integer(2)}}));
    EXPECT_TRUE(database.execute("SELECT COUNT(*) FROM scores "
                                 "QUALIFY ROW_NUMBER() OVER ()=2").rows.empty());
    expect_error([&] { (void)database.execute("SELECT SUM(score) OVER (ORDER BY id RANGE 1 PRECEDING) "
                                             "FROM scores"); },
                 ErrorCode::sql_semantic, "RANGE");
    expect_error([&] { (void)database.execute("SELECT SUM(score) OVER (ROWS BETWEEN CURRENT ROW AND "
                                             "UNBOUNDED PRECEDING) FROM scores"); },
                 ErrorCode::sql_semantic, "boundaries");
    expect_error([&] { (void)database.execute("SELECT SUM(ROW_NUMBER() OVER ()) OVER () FROM scores"); },
                 ErrorCode::sql_semantic, "windows");
}

TEST(Database, FiltersAggregatesAndChecksWindowOverflowPerFrame) {
    Database database;
    (void)database.execute("CREATE TABLE points (id INT64, score INT64)");
    (void)database.execute("INSERT INTO points VALUES (1,9223372036854775807),(2,1),(3,-1),(4,NULL)");
    const auto filtered = database.execute(
        "SELECT COUNT(*) FILTER (WHERE id<3), COUNT(*) FILTER (WHERE id>3), "
        "SUM(100/(id-1)) FILTER (WHERE id=2), COUNT(DISTINCT score) FILTER (WHERE id>1) "
        "FROM points WHERE id>0", {.threads = 4});
    EXPECT_EQ(filtered.rows, (Rows{{integer(2), integer(1), integer(100), integer(2)}}));
    EXPECT_EQ(database.execute("SELECT COUNT(*) filter FROM points").rows, (Rows{{integer(4)}}));
    const auto windows = database.execute(
        "SELECT SUM(score) FILTER (WHERE id>1) OVER (ORDER BY id), "
        "SUM(score) OVER (ORDER BY id ROWS CURRENT ROW), "
        "COUNT(*) FILTER (WHERE id=2) OVER (ORDER BY id ROWS 1 PRECEDING) FROM points ORDER BY id");
    EXPECT_EQ(windows.rows, (Rows{{Value{}, integer(9223372036854775807LL), integer(0)},
                                  {integer(1), integer(1), integer(1)},
                                  {integer(0), integer(-1), integer(1)},
                                  {integer(0), Value{}, integer(0)}}));
    expect_error([&] { (void)database.execute("SELECT SUM(score) OVER (ORDER BY id) FROM points"); },
                 ErrorCode::arithmetic, "overflow");
    expect_error([&] { (void)database.execute("SELECT COUNT(*) FILTER (WHERE score) FROM points"); },
                 ErrorCode::sql_semantic);
}

TEST(Database, SearchesPersistentIvfListsAndDetectsStaleIndexes) {
    const TempDirectory temp;
    const auto path = temp.path() / "data";
    const auto fixture = temp.path() / "items.csv";
    {
        std::ofstream out(fixture);
        out << "id,category,embedding\n";
        for (int id = 0; id < 30; ++id)
            out << id << ",a,\"[1,0]\"\n";
        for (int id = 30; id < 60; ++id)
            out << id << ",b,\"[0,1]\"\n";
        for (int id = 60; id < 90; ++id)
            out << id << ",c,\"[-1,0]\"\n";
    }
    const Schema schema({{"id", DataType::int64},
                         {"category", DataType::string},
                         {"embedding", DataType::vector, true, 2}});
    const std::string ddl =
        "INDEX search ON items USING IVF (embedding) WITH (lists=3, metric='cosine')";
    {
        Database database(path);
        ASSERT_EQ(database.import_csv("items", fixture, {.schema = schema}), 90U);
        EXPECT_EQ(database.execute("CREATE " + ddl).affected_rows, 90U);
        (void)database.execute(
            "CREATE INDEX metric_l2 ON items USING IVF (embedding) WITH (lists=3, metric='l2')");
    }
    Database reopened(path);
    const std::string base =
        "SELECT id, array_cosine_distance(embedding,[1,0]) AS distance "
        "FROM items WHERE category='a' AND id>=3 ORDER BY distance, id LIMIT 4";
    const auto exact = reopened.execute(base);
    const auto indexed = reopened.execute(base + " APPROXIMATE USING INDEX search PROBES 1");
    EXPECT_EQ(indexed.rows, exact.rows);
    EXPECT_EQ(indexed.metrics.vector_candidates, 30U);
    EXPECT_EQ(indexed.metrics.vector_lists_probed, 1U);
    EXPECT_GT(indexed.metrics.vector_index_bytes, 0U);
    EXPECT_LT(indexed.metrics.rows_scanned, exact.metrics.rows_scanned);
    EXPECT_EQ(reopened.execute(base + " APPROXIMATE USING INDEX search PROBES 3").rows, exact.rows);
    EXPECT_EQ(reopened
                  .execute("SELECT id FROM items ORDER BY array_cosine_similarity(embedding,[0,1]) "
                           "DESC, id LIMIT 1 APPROXIMATE USING INDEX search PROBES 1")
                  .rows,
              (Rows{{integer(30)}}));
    EXPECT_EQ(reopened
                  .execute("SELECT id FROM items ORDER BY array_distance([0,1],embedding), id "
                           "LIMIT 1 APPROXIMATE USING INDEX metric_l2 PROBES 1")
                  .rows,
              (Rows{{integer(30)}}));
    EXPECT_EQ(
        reopened.execute("EXPLAIN " + base + " APPROXIMATE USING INDEX search PROBES 1").rows[0][0],
        text("IVF search (1/3 lists)"));
    EXPECT_EQ(reopened.execute("SHOW INDEXES").rows[1][5], text("ready"));
    expect_error(
        [&] { (void)reopened.execute(base + " APPROXIMATE USING INDEX metric_l2 PROBES 1"); },
        ErrorCode::sql_semantic, "metric");
    expect_error([&] { (void)reopened.execute(base + " APPROXIMATE USING INDEX search PROBES 4"); },
                 ErrorCode::sql_semantic, "probes");
    expect_error(
        [&] {
            (void)reopened.execute(base + " APPROXIMATE USING INDEX search PROBES 1",
                                   {.max_scan_rows = 5});
        },
        ErrorCode::resource_limit, "row scan limit");
    expect_error(
        [&] {
            (void)reopened.execute("CREATE OR REPLACE INDEX search ON items USING IVF "
                                   "(embedding) WITH (lists=100)");
        },
        ErrorCode::constraint);
    EXPECT_EQ(reopened.execute(base + " APPROXIMATE USING INDEX search PROBES 1").rows, exact.rows);

    (void)reopened.execute(
        "INSERT INTO items VALUES (100,'a',[1,0.1]),(101,'a',NULL),(102,'a',[0,0])");
    {
        std::ofstream out(fixture);
        out << "id,category,embedding\n103,b,\"[0,1]\"\n";
    }
    ASSERT_EQ(reopened.import_csv("items", fixture, {.schema = schema, .append = true}), 1U);

    Database appended(path);
    const std::string partial = " APPROXIMATE USING INDEX search PROBES 1";
    const std::string latest = "SELECT id FROM items WHERE category='a' AND id>=100 "
                               "ORDER BY array_cosine_distance(embedding,[1,0.1]), id LIMIT 10";
    EXPECT_EQ(appended.execute("SHOW INDEXES").rows[1][5], text("append_pending"));
    const auto combined = appended.execute(latest + partial);
    EXPECT_EQ(combined.rows, (Rows{{integer(100)}}));
    EXPECT_EQ(combined.metrics.vector_candidates, 30U);
    EXPECT_EQ(combined.metrics.vector_tail_rows_scanned, 4U);
    EXPECT_EQ(combined.metrics.rows_scanned, 34U);
    EXPECT_EQ(appended.execute("EXPLAIN " + latest + partial).rows[0][0],
              text("IVF search (1/3 lists, 4 appended rows scanned exactly)"));
    expect_error(
        [&] { (void)appended.execute(latest + partial, {.max_scan_rows = 33}); },
        ErrorCode::resource_limit, "row scan limit");
    expect_error(
        [&] { (void)appended.execute("REFRESH INDEX search", {.max_scan_rows = 3}); },
        ErrorCode::resource_limit, "row scan limit");
    EXPECT_EQ(appended.execute(latest + partial).rows, combined.rows);
    EXPECT_EQ(appended.execute("SHOW INDEXES").rows[1][5], text("append_pending"));

    const auto refresh = appended.execute("REFRESH INDEX search", {.max_scan_rows = 4});
    EXPECT_EQ(refresh.affected_rows, 2U);
    EXPECT_EQ(refresh.metrics.rows_scanned, 4U);
    EXPECT_EQ(appended.execute("SHOW INDEXES").rows[1][5], text("ready"));
    EXPECT_EQ(appended.execute("REFRESH INDEX search", {.max_scan_rows = 0}).affected_rows, 0U);
    const auto l2 = appended.execute("REFRESH INDEX metric_l2");
    EXPECT_EQ(l2.affected_rows, 3U);
    EXPECT_EQ(l2.metrics.rows_scanned, 4U);
    (void)appended.execute("INSERT INTO items VALUES (105,'ignored',NULL)");
    const auto refresh_null = appended.execute("REFRESH INDEX search");
    EXPECT_EQ(refresh_null.affected_rows, 0U);
    EXPECT_EQ(refresh_null.metrics.rows_scanned, 1U);
    EXPECT_EQ(appended.execute("SHOW INDEXES").rows[1][5], text("ready"));

    Database refreshed(path);
    EXPECT_EQ(refreshed.execute(latest + partial).rows, combined.rows);
    EXPECT_EQ(refreshed.execute(latest + partial).metrics.vector_tail_rows_scanned, 0U);
    EXPECT_EQ(refreshed.execute("SELECT id FROM items ORDER BY array_distance(embedding,[0,0]), id "
                                "LIMIT 1 APPROXIMATE USING INDEX metric_l2 PROBES 1").rows,
              (Rows{{integer(102)}}));
    const std::string unfiltered =
        "SELECT id FROM items ORDER BY array_cosine_distance(embedding,[1,0]),id LIMIT 100";
    EXPECT_EQ(refreshed.execute(unfiltered + " APPROXIMATE USING INDEX search PROBES 3").rows,
              refreshed.execute(unfiltered).rows);
    refreshed.verify();

    (void)reopened.execute("UPDATE items SET embedding=[-1,0] WHERE id=100");
    EXPECT_EQ(reopened.execute("SHOW INDEXES").rows[1][5], text("stale"));
    expect_error([&] { (void)reopened.execute(latest + partial); }, ErrorCode::sql_semantic, "stale");
    expect_error([&] { (void)reopened.execute("REFRESH INDEX search"); },
                 ErrorCode::sql_semantic, "stale");
    EXPECT_EQ(reopened.execute("CREATE OR REPLACE " + ddl).affected_rows, 92U);
    reopened.backup(temp.path() / "backup");
    Database restored(temp.path() / "backup");
    EXPECT_TRUE(restored.execute("SHOW INDEXES").rows.empty());
    EXPECT_EQ(restored.execute(base).rows, reopened.execute(base).rows);
    {
        std::fstream file(path / "search.svi", std::ios::in | std::ios::out | std::ios::binary);
        file.seekp(-1, std::ios::end);
        file.put(1);
    }
    (void)reopened.execute("INSERT INTO items VALUES (104,'b',[0,1])");
    expect_error([&] { (void)reopened.execute("REFRESH INDEX search"); },
                 ErrorCode::database_format, "vector index");
    EXPECT_FALSE(std::filesystem::exists(path / ".stratum-index.pending"));
    EXPECT_EQ(reopened.execute("SHOW INDEXES").rows[1][5], text("append_pending"));
    expect_error([&] { reopened.verify(); }, ErrorCode::database_format, "vector index");
    EXPECT_EQ(reopened.execute(base).rows, exact.rows);
    (void)reopened.execute("DROP INDEX search");
    (void)reopened.execute("DROP INDEX IF EXISTS search");
    reopened.verify();
}

TEST(Database, QualifiesRankingWindowsAndOutputAliases) {
    Database database;
    (void)database.execute("CREATE TABLE scores (id INT64, kind TEXT, score INT64)");
    (void)database.execute("INSERT INTO scores VALUES (0,'a',5),(1,'a',20),(2,'b',10),(3,'b',20)");
    const auto top = database.execute("SELECT id, 100 / id AS ratio, ROW_NUMBER() OVER (PARTITION "
                                      "BY kind ORDER BY score DESC) AS position "
                                      "FROM scores QUALIFY position=1 ORDER BY id");
    EXPECT_EQ(top.rows, (Rows{{integer(1), integer(100), integer(1)},
                              {integer(3), integer(33), integer(1)}}));
    EXPECT_EQ(database
                  .execute("SELECT id FROM scores WHERE id>0 QUALIFY RANK() OVER (ORDER BY score "
                           "DESC)=1 ORDER BY id LIMIT 1 OFFSET 1")
                  .rows,
              (Rows{{integer(3)}}));
    EXPECT_EQ(
        database
            .execute("SELECT id FROM scores QUALIFY ROW_NUMBER() OVER (ORDER BY id)<=2 OFFSET 1")
            .rows,
        (Rows{{integer(1)}}));
    expect_error([&] { (void)database.execute("SELECT id FROM scores QUALIFY id>0"); },
                 ErrorCode::sql_semantic, "QUALIFY requires");
    expect_error(
        [&] {
            (void)database.execute("SELECT id AS x, score AS x, ROW_NUMBER() OVER () "
                                   "FROM scores QUALIFY x=1");
        },
        ErrorCode::sql_semantic, "ambiguous");
}

} // namespace
} // namespace stratum
