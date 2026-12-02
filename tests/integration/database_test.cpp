#include <algorithm>
#include <chrono>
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

} // namespace
} // namespace stratum
