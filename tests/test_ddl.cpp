// Phase 3B DDL tests.
//
// Usage: jet4_test_ddl <jackcess-fixture.mdb> <output-dir> <blank-template.mdb>
//
// The fixture is authored by MakeDdlFixtures.java (Jackcess).  Every DDL
// operation is applied inside a transaction, committed atomically, reopened
// and checked with the engine.  run_ddl.sh then reads the result back with
// Jackcess DdlCheck so the same file is validated by the oracle.

#include "jet4/database.h"
#include "jet4/schema.h"
#include "jet4/table.h"
#include "jet4/tdef.h"
#include "jet4/types.h"
#include "jet4/validator.h"

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

namespace {

int failures = 0;
int checks = 0;

void check(bool ok, const std::string& what) {
    ++checks;
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    }
}

int col_number(const jet4::TableDef& td, const std::string& name) {
    for (const auto& c : td.columns) {
        if (c.name == name) return c.column_number;
    }
    return -1;
}

void set(jet4::TableDef& td, std::vector<jet4::Value>& vals,
         const std::string& name, jet4::Value value) {
    const int n = col_number(td, name);
    if (n < 0) return;
    if (vals.size() <= static_cast<std::size_t>(n)) vals.resize(n + 1);
    vals[static_cast<std::size_t>(n)] = std::move(value);
}

const jet4::Value* get(const jet4::Row& row, const jet4::TableDef& td,
                       const std::string& name) {
    const int n = col_number(td, name);
    if (n < 0 || static_cast<std::size_t>(n) >= row.values.size()) return nullptr;
    return &row.values[static_cast<std::size_t>(n)];
}

bool has_column(const jet4::TableDef& td, const std::string& name) {
    return col_number(td, name) >= 0;
}

const jet4::IndexDef* find_index(const jet4::TableDef& td, const std::string& name) {
    for (const auto& i : td.indexes) if (i.name == name) return &i;
    return nullptr;
}

} // anon

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "Usage: %s <fixture.mdb> <out-dir> <template.mdb>\n", argv[0]);
        return 2;
    }
    const std::string source = argv[1];
    const std::filesystem::path out = argv[2];
    const std::string tmpl = argv[3];
    std::filesystem::create_directories(out);
    const std::string work = (out / "ddl-work.mdb").string();
    std::filesystem::copy_file(source, work,
                               std::filesystem::copy_options::overwrite_existing);

    std::uint32_t auto_before = 0;
    {
        auto db = jet4::Database::open(work);
        check(db.ok(), "open fixture");
        if (!db.ok()) return 1;
        auto info = db.value().table_info("Auto");
        check(info.ok() && info.value().has_value(), "Auto table exists");
        if (info.ok() && info.value().has_value()) auto_before = info.value()->def.last_autonumber;
        check(auto_before > 0, "Auto last_autonumber is populated");
    }

    // ---- Phase 1: add fixed/variable/memo columns and insert a new row ----
    {
        auto db = jet4::Database::open(work);
        check(db.ok(), "reopen for add_column");
        if (!db.ok()) return 1;
        auto tx = db.value().begin();
        check(tx.ok(), "begin add_column transaction");
        if (!tx.ok()) return 1;

        jet4::ColumnSpec nick;
        nick.name = "Nickname";
        nick.type = 0x0A;
        nick.size = 40;
        nick.properties.add(jet4::Property{"Description", 0, 0x0C, std::string("nickname")});
        check(db.value().add_column("People", nick).ok(), "add variable TEXT column");

        jet4::ColumnSpec score;
        score.name = "Score";
        score.type = 0x04;
        check(db.value().add_column("People", score).ok(), "add fixed LONG column");

        jet4::ColumnSpec bio;
        bio.name = "Bio";
        bio.type = 0x0C;
        check(db.value().add_column("People", bio).ok(), "add MEMO column");

        auto info = db.value().table_info("People");
        check(info.ok() && info.value().has_value(), "People after add_column");
        if (info.ok() && info.value().has_value()) {
            const auto& td = info.value()->def;
            check(has_column(td, "Nickname"), "Nickname present");
            check(!td.columns[static_cast<std::size_t>(col_number(td, "Nickname"))].fixed,
                  "Nickname stored variable length");
            check(td.columns[static_cast<std::size_t>(col_number(td, "Score"))].fixed,
                  "Score stored fixed length");
            check(has_column(td, "Bio"), "Bio present");
            check(td.lval_refs.size() == 2, "memo columns have LVAL maps");
        }

        auto t = db.value().table("People");
        check(t.ok(), "open People for insert");
        if (!t.ok()) return 1;
        std::vector<jet4::Value> vals;
        set(t.value().def, vals, "Id", std::int32_t{100});
        set(t.value().def, vals, "Name", std::string("Dora"));
        set(t.value().def, vals, "Age", std::int32_t{33});
        set(t.value().def, vals, "Notes", std::string("new row"));
        set(t.value().def, vals, "Salary", jet4::Money{333333});
        set(t.value().def, vals, "Active", true);
        set(t.value().def, vals, "Nickname", std::string("Dee"));
        set(t.value().def, vals, "Score", std::int32_t{777});
        std::string long_bio;
        for (int i = 0; i < 200; ++i) long_bio += "memo segment ";
        set(t.value().def, vals, "Bio", long_bio);
        auto ir = t.value().insert(vals);
        check(ir.ok(), "insert row using new columns");
        auto com = tx.value().commit();
        check(com.ok(), "commit add_column transaction");
    }

    {
        auto db = jet4::Database::open(work);
        check(db.ok(), "reopen after add_column");
        if (!db.ok()) return 1;
        auto t = db.value().table("People");
        check(t.ok(), "People reopened");
        if (t.ok()) {
            auto rows = t.value().scan_rows();
            check(rows.ok(), "scan People after add_column");
            if (rows.ok()) {
                check(rows.value().size() == 4, "new row count is 4");
                bool found = false;
                for (const auto& r : rows.value()) {
                    const auto* id = get(r, t.value().def, "Id");
                    if (id == nullptr || !std::holds_alternative<std::int32_t>(*id) ||
                        std::get<std::int32_t>(*id) != 100) continue;
                    found = true;
                    const auto* nick = get(r, t.value().def, "Nickname");
                    check(nick && std::holds_alternative<std::string>(*nick) &&
                              std::get<std::string>(*nick) == "Dee",
                          "new row Nickname value");
                    const auto* score = get(r, t.value().def, "Score");
                    check(score && std::holds_alternative<std::int32_t>(*score) &&
                              std::get<std::int32_t>(*score) == 777,
                          "new row Score value");
                    const auto* bio = get(r, t.value().def, "Bio");
                    check(bio && std::holds_alternative<std::string>(*bio) &&
                              std::get<std::string>(*bio).size() > 64,
                          "new row long Bio value");
                }
                check(found, "inserted row found");
                // Existing rows must read the new columns as null.
                for (const auto& r : rows.value()) {
                    const auto* id = get(r, t.value().def, "Id");
                    if (id == nullptr || std::get<std::int32_t>(*id) == 100) continue;
                    const auto* nick = get(r, t.value().def, "Nickname");
                    check(nick == nullptr || std::holds_alternative<std::monostate>(*nick),
                          "old rows have null new column");
                }
            }
        }
        auto info = db.value().table_info("People");
        check(info.ok() && info.value().has_value(), "properties after add_column");
        if (info.ok() && info.value().has_value()) {
            const jet4::PropertyMaps& maps = info.value()->properties;
            const auto* map = maps.column("Nickname");
            check(map != nullptr && map->text("Description") == "nickname",
                  "add_column property map persisted");
        }
    }

    // ---- Phase 2: indexes, rename column/table, drop column/table ----
    {
        auto db = jet4::Database::open(work);
        check(db.ok(), "reopen for DDL phase 2");
        if (!db.ok()) return 1;
        auto tx = db.value().begin();
        check(tx.ok(), "begin DDL phase 2 transaction");
        if (!tx.ok()) return 1;

        // System tables are preserved but never edited.
        jet4::ColumnSpec illegal;
        illegal.name = "Bogus";
        illegal.type = 0x04;
        check(!db.value().add_column("MSysObjects", illegal).ok(),
              "system table rejects add_column");
        check(!db.value().rename_table("MSysObjects", "MSysObjectsX").ok(),
              "system table rejects rename_table");
        check(!db.value().drop_table("MSysObjects").ok(),
              "system table rejects drop_table");

        jet4::IndexSpec ix;
        ix.name = "IX_Nick";
        ix.columns = {"Nickname"};
        ix.properties.add(jet4::Property{"Description", 0, 0x0C, std::string("nick index")});
        check(db.value().create_index("People", ix).ok(), "create index");
        check(db.value().rename_index("People", "IX_Nick", "IX_Nickname").ok(),
              "rename index");
        check(db.value().rename_column("People", "Nickname", "Alias").ok(),
              "rename column");

        jet4::IndexSpec uq;
        uq.name = "IX_Total";
        uq.columns = {"Total"};
        uq.unique = true;
        check(db.value().create_index("Orders", uq).ok(), "create unique index");
        jet4::IndexSpec dup;
        dup.name = "IX_DupPerson";
        dup.columns = {"PersonId"};
        dup.unique = true;
        check(!db.value().create_index("Orders", dup).ok(),
              "duplicate unique keys rejected");
        {
            auto after = db.value().table_info("Orders");
            check(after.ok() && after.value().has_value(),
                  "Orders info after rejected index");
            if (after.ok() && after.value().has_value()) {
                check(find_index(after.value()->def, "IX_DupPerson") == nullptr,
                      "rejected unique index leaves no definition");
            }
        }
        check(db.value().create_index("Orders", jet4::IndexSpec{
                  "IX_Person", {"PersonId"}, {}, false, false, false, {}}).ok(),
              "create single-column index");
        check(db.value().drop_index("Orders", "IX_Person").ok(), "drop index");

        jet4::ColumnSpec extra;
        extra.name = "Stamp";
        extra.type = 0x04;
        check(db.value().add_column("Orders", extra).ok(), "add column before rename table");
        check(db.value().drop_column("Orders", "Stamp").ok(), "drop column");

        check(db.value().rename_table("Orders", "Purchases").ok(), "rename table");

        // Renaming a column must be visible in the definition, its property
        // map and any index that referenced it, before the table is dropped.
        {
            auto info = db.value().table_info("People");
            check(info.ok() && info.value().has_value(), "People info after rename");
            if (info.ok() && info.value().has_value()) {
                const jet4::TableDef& td = info.value()->def;
                check(has_column(td, "Alias"), "renamed column present");
                check(!has_column(td, "Nickname"), "old column name absent");
                const jet4::IndexDef* ixdef = find_index(td, "IX_Nickname");
                check(ixdef != nullptr, "renamed index present");
                check(find_index(td, "IX_Nick") == nullptr, "old index name absent");
                if (ixdef != nullptr) {
                    check(ixdef->column_numbers.size() == 1 &&
                              ixdef->column_numbers[0] ==
                                  td.columns[static_cast<std::size_t>(col_number(td, "Alias"))].column_number,
                          "renamed index still targets renamed column");
                }
                const jet4::PropertyMaps& maps = info.value()->properties;
                const jet4::PropertyMap* colmap = maps.column("Alias");
                check(colmap != nullptr && colmap->text("Description") == "nickname",
                      "column property map migrated on rename");
                check(maps.column("Nickname") == nullptr,
                      "old column property map removed");
                const jet4::PropertyMap* idxmap = maps.index("IX_Nickname");
                check(idxmap != nullptr && idxmap->text("Description") == "nick index",
                      "index property map migrated on rename");
                check(maps.index("IX_Nick") == nullptr,
                      "old index property map removed");
            }
        }

        // Columns referenced by a relationship must be renamed in
        // MSysRelationships too (and restored before the relationship is
        // dropped so the fixture relation keeps its original shape).
        check(db.value().rename_column("People", "Id", "PersonKey").ok(),
              "rename relationship column");
        {
            auto rels0 = db.value().relationships();
            check(rels0.ok(), "relationships after column rename");
            if (rels0.ok()) {
                bool saw = false;
                for (const auto& r : rels0.value()) {
                    if (r.name != "OrdersPeople") continue;
                    saw = true;
                    check(r.columns.size() == 1 &&
                              r.columns[0].to_column == "PersonKey",
                          "relationship referenced column renamed");
                }
                check(saw, "relationship survives column rename");
            }
        }
        check(db.value().rename_column("People", "PersonKey", "Id").ok(),
              "restore relationship column");

        auto rels = db.value().relationships();
        check(rels.ok(), "relationships after rename table");
        if (rels.ok()) {
            bool saw = false;
            for (const auto& r : rels.value()) {
                if (r.name != "OrdersPeople") continue;
                saw = true;
                check(r.from_table == "Purchases", "relationship from table renamed");
                check(r.to_table == "People", "relationship to table retained");
            }
            check(saw, "fixture relationship still present");
        }

        check(db.value().drop_relationship("OrdersPeople").ok(), "drop relationship");

        jet4::Relationship self;
        self.name = "PurchasesSelf";
        self.flags = 0x2;
        self.from_table = "Purchases";
        self.to_table = "Purchases";
        self.columns.push_back({"PersonId", "Id"});
        check(db.value().create_relationship(self).ok(), "create relationship");
        auto rels2 = db.value().relationships();
        if (rels2.ok()) {
            bool found = false;
            for (const auto& r : rels2.value()) {
                if (r.name != "PurchasesSelf") continue;
                found = true;
                check(r.to_table == "Purchases" && r.from_table == "Purchases",
                      "created relationship endpoints");
                check(r.columns.size() == 1 && r.columns[0].to_column == "PersonId" &&
                          r.columns[0].from_column == "Id",
                      "created relationship columns");
            }
            check(found, "created relationship present");
        }

        // Referential-integrity relationships require an existing matching
        // unique index on the primary columns (Purchases.Id is the PK).
        jet4::Relationship ri;
        ri.name = "PurchasesRI";
        ri.flags = 0; // bit 0x2 clear => referential integrity enforced
        ri.from_table = "Purchases";
        ri.to_table = "Purchases";
        ri.columns.push_back({"PersonId", "Id"});
        check(db.value().create_relationship(ri).ok(), "create RI relationship");
        auto rels3 = db.value().relationships();
        if (rels3.ok()) {
            bool found = false;
            for (const auto& r : rels3.value()) {
                if (r.name != "PurchasesRI") continue;
                found = true;
                check(r.referential_integrity(), "RI relationship keeps its flag");
            }
            check(found, "RI relationship present");
        }
        check(!db.value().drop_index("Purchases", "PrimaryKey").ok(),
              "RI backing index cannot be dropped");
        {
            auto pk_info = db.value().table_info("Purchases");
            check(pk_info.ok() && pk_info.value().has_value() &&
                      find_index(pk_info.value()->def, "PrimaryKey") != nullptr,
                  "rejected index drop leaves the index intact");
        }

        check(db.value().drop_table("People").ok(), "drop table");

        auto com = tx.value().commit();
        check(com.ok(), "commit DDL phase 2");
    }

    {
        auto db = jet4::Database::open(work);
        check(db.ok(), "reopen after DDL phase 2");
        if (!db.ok()) return 1;

        auto tables = db.value().tables();
        check(tables.ok(), "tables after DDL");
        bool people = false, purchases = false;
        if (tables.ok()) {
            for (const auto& t : tables.value()) {
                if (t.object.name == "People") people = true;
                if (t.object.name == "Purchases") purchases = true;
            }
        }
        check(!people, "People dropped");
        check(purchases, "Purchases renamed");

        auto info = db.value().table_info("Purchases");
        check(info.ok() && info.value().has_value(), "Purchases info");
        if (info.ok() && info.value().has_value()) {
            check(has_column(info.value()->def, "Total"), "Purchases keeps Total");
            check(find_index(info.value()->def, "IX_Total") != nullptr,
                  "unique index preserved");
            check(find_index(info.value()->def, "IX_Person") == nullptr,
                  "dropped index absent");
            check(!has_column(info.value()->def, "Stamp"), "dropped column absent");
        }

        auto rels = db.value().relationships();
        check(rels.ok() && rels.value().size() == 2,
              "both created relationships survive");
        if (rels.ok()) {
            bool self = false, ri = false;
            for (const auto& r : rels.value()) {
                if (r.name == "PurchasesSelf") {
                    self = true;
                    check(r.from_table == "Purchases" && r.to_table == "Purchases",
                          "surviving relationship endpoints");
                    check(r.columns.size() == 1 && r.columns[0].from_column == "Id" &&
                              r.columns[0].to_column == "PersonId",
                          "surviving relationship columns");
                    check(!r.referential_integrity(), "self relationship is non-RI");
                } else if (r.name == "PurchasesRI") {
                    ri = true;
                    check(r.referential_integrity(), "RI relationship survives");
                }
            }
            check(self, "non-RI relationship survives");
            check(ri, "RI relationship survives");
        }

        auto val = jet4::Validator::validate(work, jet4::Check::Full);
        check(val.ok(), "full validation after DDL");
        if (!val.ok()) std::fprintf(stderr, "validator reported an error\n");
    }

    // ---- Phase 3: compact must carry DDL changes and last_autonumber ----
    const std::string compacted = (out / "ddl-compacted.mdb").string();
    {
        std::filesystem::remove(compacted);
        auto st = jet4::Database::compact(work, compacted, tmpl);
        check(st.ok(), "compact after DDL");
        if (st.ok()) {
            auto db = jet4::Database::open(compacted);
            check(db.ok(), "open compacted DDL database");
            if (db.ok()) {
                auto info = db.value().table_info("Auto");
                check(info.ok() && info.value().has_value(), "Auto in compacted db");
                if (info.ok() && info.value().has_value()) {
                    check(info.value()->def.last_autonumber == auto_before,
                          "compact preserves last_autonumber");
                }
                auto tables = db.value().tables();
                bool purchases = false, people = false;
                if (tables.ok()) {
                    for (const auto& t : tables.value()) {
                        if (t.object.name == "Purchases") purchases = true;
                        if (t.object.name == "People") people = true;
                    }
                }
                check(purchases && !people, "compact carries DDL table shape");
                auto crels = db.value().relationships();
                check(crels.ok() && crels.value().size() == 2,
                      "compact preserves created relationships");
                auto val = jet4::Validator::validate(compacted, jet4::Check::Full);
                check(val.ok(), "compacted DDL database validates");
            }
        }
    }

    std::fprintf(stderr, "test_ddl: %d checks, %d failures\n", checks, failures);
    return failures == 0 ? 0 : 1;
}
