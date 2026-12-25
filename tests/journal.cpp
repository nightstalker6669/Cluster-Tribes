#include "../src/journal.hpp"
#include "../src/roster_delta.hpp"
#include <cassert>
#include <iostream>

int main(int argc, char** argv)
{
    assert(argc == 2);
    const std::filesystem::path path(argv[1]);
    assert(!std::filesystem::exists(path));
    Journal original, reopened;
    original.Open(path);
    original.Put("join:1", {{"action","reserve"},{"data",{{"reservation","stable ticket"}}}});
    original.Put("edit:5", {{"action","commit"},{"data",{{"event","stable event"}}}});
    reopened.Open(path);
    assert(reopened.Entries() == original.Entries());
    reopened.Put("join:1", {{"action","creating"}});
    reopened.Erase("edit:5");
    original.Open(path);
    assert(original.Entries().size() == 1 && original.Entries().at("join:1").at("action") == "creating");

    auto temp = path;
    temp += L".tmp";
    std::filesystem::create_directory(temp);
    bool rejected = false;
    try { original.Put("unwritten", {{"action","bind"}}); }
    catch (const std::runtime_error&) { rejected = true; }
    assert(rejected && !original.Entries().contains("unwritten"));
    reopened.Open(path);
    assert(reopened.Entries() == original.Entries());
    std::filesystem::remove(temp);
    std::filesystem::remove(path);

    using Json = nlohmann::json;
    Json member{{"survivor",10},{"role","member"},{"rank",255}};
    Json admin = member;
    admin["role"] = "admin";
    Json shared{{"name","Shared"},{"ranks",Json::array()},{"members",{{"online",admin},{"offline",member}}}};
    Json before{{"name","Shared"},{"ranks",Json::array()},{"members",{{"online",member}}}};
    auto after = before;
    after["members"]["online"]["rank"] = 0;
    assert(NativeDelta(shared,before,after).at("members").at("online") ==
           Json({{"survivor",10},{"role","admin"},{"rank",0}}));
    assert(NativeDelta(shared,before,after).at("members").contains("offline"));
    after["members"].erase("online");
    const auto removed = NativeDelta(shared,before,after).at("members");
    assert(!removed.contains("online") && removed.contains("offline"));
    std::cout << "PASS: durable journal replay, failed-write preservation, and sparse native roster updates.\n";
}
