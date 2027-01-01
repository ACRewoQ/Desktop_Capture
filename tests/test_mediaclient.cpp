// libs/mediaclient against the stand-in server: JSON, locations, listings, ranges, the memory budget,
// timeouts and cancel.

#include "dc/mediaclient/byte_source.hpp"
#include "dc/mediaclient/fake_server.hpp"
#include "dc/mediaclient/json.hpp"
#include "dc/mediaclient/media_client.hpp"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <thread>

using namespace dc::mediaclient;
using namespace std::chrono_literals;

namespace {
std::string pattern(std::size_t n) {
    std::string s(n, '\0');
    for (std::size_t i = 0; i < n; ++i) s[i] = static_cast<char>((i * 131 + i / 977) & 0xFF);
    return s;
}
} // namespace

TEST_CASE("media client JSON: parse, escapes, lookups that do not throw", "[mediaclient]") {
    auto j = parseJson(R"({"a":[1,2.5,"x\u00e9\ud83d\ude00"],"b":{"c":true,"d":null},"e":"line\nnext"})");
    REQUIRE(j);
    CHECK((*j)["a"][0].num() == 1);
    CHECK((*j)["a"][1].num() == 2.5);
    CHECK((*j)["a"][2].str() == "x\xC3\xA9\xF0\x9F\x98\x80");
    CHECK((*j)["b"]["c"].flag());
    CHECK((*j)["b"]["d"].isNull());
    CHECK((*j)["missing"]["deeper"][3].str("fallback") == "fallback");
    CHECK(parseJson(j->dump())->dump() == j->dump());
    CHECK_FALSE(parseJson("{\"a\":1,}"));
    CHECK_FALSE(parseJson("[1 2]"));
    CHECK(jsonQuote("a\"b\\c\x01") == "\"a\\\"b\\\\c\\u0001\"");
}

TEST_CASE("server locations: roots and paths that cannot leave the root", "[mediaclient]") {
    auto loc = parseLocation("server:music/アルバム/01 曲.mp3");
    REQUIRE(loc);
    CHECK(loc->root == "music");
    CHECK(loc->path == "アルバム/01 曲.mp3");
    CHECK(makeLocation("video", "a/b.mp4") == "server:video/a/b.mp4");
    CHECK_FALSE(parseLocation("server:etc/passwd"));
    CHECK_FALSE(parseLocation("server:music/../x.mp3"));
    CHECK_FALSE(parseLocation("server:music/a//b.mp3"));
    CHECK_FALSE(parseLocation("server:music/a\\b.mp3"));
    CHECK_FALSE(parseLocation("server:music/"));
    CHECK_FALSE(parseLocation("C:/music/a.mp3"));
    CHECK(MediaClient::fileTarget(*loc) == "/api/v1/file/music/%E3%82%A2%E3%83%AB%E3%83%90%E3%83%A0/01%20%E6%9B%B2.mp3");
    CHECK(locationFileName("server:music/a/01.mp3") == "01.mp3");
}

TEST_CASE("media client: status, listing filtered to the relayed fields, search", "[mediaclient]") {
    FakeMediaServer fake;
    fake.addFile("music", "アルバム/01.mp3", "abc", R"({"title":"曲","artist":"歌手","duration":241.3})");
    fake.addFile("music", "アルバム/サブ/02.flac", "defg");
    MediaClient c(fake.port());

    ClientStatus st;
    REQUIRE(c.status(st).ok());
    CHECK(st.signedIn);
    CHECK(st.user == "reo");

    Json list;
    REQUIRE(c.getJson(MediaClient::query("/list", {{"root", "music"}, {"path", "アルバム"}}), list).ok());
    const Json items = compactItems(list["items"], "music", "アルバム");
    REQUIRE(items.size() == 2);
    CHECK(items[0]["name"].str() == "サブ");
    CHECK(items[0]["folder"].flag());
    CHECK(items[1]["location"].str() == "server:music/アルバム/01.mp3");
    CHECK(items[1]["title"].str() == "曲");
    CHECK(items[1]["duration_ms"].num() == 241300);
    CHECK(items[1]["size"].num() == 3);
    CHECK(items[1]["secret_field"].isNull());

    Json found;
    REQUIRE(c.getJson(MediaClient::query("/search", {{"q", "02"}}), found).ok());
    const Json hits = compactItems(found["items"], "", "");
    REQUIRE(hits.size() == 1);
    CHECK(hits[0]["location"].str() == "server:music/アルバム/サブ/02.flac");

    fake.setSignedIn(false);
    CHECK(c.status(st).kind == Outcome::Kind::SignedOut);
    CHECK(c.getJson("/list?root=music", list).kind == Outcome::Kind::SignedOut);
}

TEST_CASE("media client: nobody listening, a stuck client, cancel", "[mediaclient]") {
    std::uint16_t freePort = 0;
    {
        FakeMediaServer gone;
        freePort = gone.port();
    }
    MediaClient none(freePort);
    ClientStatus st;
    CHECK(none.status(st).kind == Outcome::Kind::Unreachable);

    FakeMediaServer slow;
    slow.setDelayMs(3000);
    MediaClient c(slow.port());
    std::atomic<bool> cancel{false};
    std::thread t([&] {
        std::this_thread::sleep_for(200ms);
        cancel = true;
    });
    const auto start = std::chrono::steady_clock::now();
    CHECK(c.status(st, &cancel).kind == Outcome::Kind::Cancelled);
    CHECK(std::chrono::steady_clock::now() - start < 1500ms);
    t.join();
}

TEST_CASE("server files: sizes, ranges, chunked source, whole file within the budget", "[mediaclient]") {
    FakeMediaServer fake;
    const std::string data = pattern(ServerSource::kChunk * 2 + 12345);
    fake.addFile("music", "a/long.flac", data);
    MediaClient c(fake.port());
    const ServerLocation loc{"music", "a/long.flac"};

    std::uint64_t size = 0;
    REQUIRE(c.fileSize(loc, size).ok());
    CHECK(size == data.size());
    std::string part;
    REQUIRE(c.fileRange(loc, 1000, 500, part).ok());
    CHECK(part == data.substr(1000, 500));
    REQUIRE(c.fileRange(loc, data.size() - 10, 500, part).ok());
    CHECK(part == data.substr(data.size() - 10));
    CHECK(c.fileSize({"music", "a/none.flac"}, size).kind == Outcome::Kind::NotFound);

    Outcome o;
    auto src = ServerSource::open(c, loc, &o);
    REQUIRE(src);
    CHECK(src->size() == data.size());
    std::string buf(200000, '\0');
    REQUIRE(src->read(ServerSource::kChunk - 100, buf.data(), buf.size()) == static_cast<long long>(buf.size()));
    CHECK(buf == data.substr(ServerSource::kChunk - 100, buf.size()));
    const int before = fake.fileRequests();
    REQUIRE(src->read(ServerSource::kChunk, buf.data(), 1000) == 1000); // kept chunk: no request
    CHECK(fake.fileRequests() == before);
    CHECK(src->read(data.size(), buf.data(), 10) == 0);

    auto& budget = MemoryBudget::instance();
    const auto oldLimit = budget.limit();
    {
        std::string whole;
        MemoryLease lease;
        REQUIRE(readWholeFile(c, loc, 64 << 20, whole, lease).ok());
        CHECK(whole == data);
        CHECK(lease.bytes() == data.size());
        budget.setLimit(budget.used() + 1000);
        std::string again;
        MemoryLease lease2;
        auto r = readWholeFile(c, loc, 64 << 20, again, lease2);
        CHECK(r.kind == Outcome::Kind::Error);
        CHECK(r.message == "memory limit reached");
        CHECK(readWholeFile(c, loc, 1000, again, lease2).message.find("too large") != std::string::npos);
    }
    budget.setLimit(oldLimit);
}
