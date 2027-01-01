// BGM players (apps/mixd/src/player.*): local and server songs, queue control, waiting for the media
// client, and the players behind the control server (relay methods, queue methods, player tracks).

#include "controller.hpp"
#include "device_manager.hpp"
#include "engine.hpp"
#include "fake_backend.hpp"
#include "media_server.hpp"
#include "player.hpp"

#include "dc/control/client.hpp"
#include "dc/mediaclient/fake_server.hpp"
#include "dc/mediaclient/json.hpp"

#include <catch2/catch_test_macros.hpp>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

using namespace dc;
using namespace dc::mixd;
using namespace std::chrono_literals;

namespace {

// 16-bit mono WAV, a sine at freq (not 48 kHz on purpose: the player converts)
std::string wavBytes(double seconds, double freq, int rate = 44100) {
    const auto frames = static_cast<std::uint32_t>(seconds * rate);
    std::string b;
    auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(static_cast<char>((v >> (8 * i)) & 0xff)); };
    auto u16 = [&](std::uint16_t v) { b.push_back(static_cast<char>(v & 0xff)); b.push_back(static_cast<char>(v >> 8)); };
    b += "RIFF";
    u32(36 + frames * 2);
    b += "WAVEfmt ";
    u32(16);
    u16(1);
    u16(1);
    u32(static_cast<std::uint32_t>(rate));
    u32(static_cast<std::uint32_t>(rate) * 2);
    u16(2);
    u16(16);
    b += "data";
    u32(frames * 2);
    for (std::uint32_t i = 0; i < frames; ++i)
        u16(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(12000.0 * std::sin(6.283185307179586 * freq * i / rate)))));
    return b;
}

std::filesystem::path tempFolder(const std::string& name) {
    auto p = std::filesystem::temp_directory_path() / ("dc_player_test_" + name);
    std::filesystem::remove_all(p);
    std::filesystem::create_directories(p);
    return p;
}

void writeFile(const std::filesystem::path& p, const std::string& bytes) {
    std::ofstream f(p, std::ios::binary);
    f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// Plays the audio thread's part: renders blocks faster than real time (but not much: the decoder must
// keep up) and returns the loudest sample.
float renderFor(PlayerOutput& out, std::chrono::milliseconds wall, int blocksPerMs = 1) {
    float peak = 0;
    const auto end = std::chrono::steady_clock::now() + wall;
    while (std::chrono::steady_clock::now() < end) {
        for (int i = 0; i < blocksPerMs; ++i) {
            out.render(256);
            for (int f = 0; f < 256; ++f) peak = std::max(peak, std::fabs(out.bus(0)[f]));
        }
        std::this_thread::sleep_for(1ms);
    }
    return peak;
}

template <class Pred>
bool renderUntil(PlayerOutput& out, Pred pred, std::chrono::milliseconds timeout = 5s) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < end) {
        if (pred()) return true;
        renderFor(out, 5ms);
    }
    return pred();
}

std::string queueOf(const std::vector<std::string>& locations) {
    std::vector<Player::Item> items;
    for (const auto& l : locations) items.push_back({l, {}, {}, 0});
    return Player::queueJson(items);
}

} // namespace

TEST_CASE("player queue JSON round trip and bad entries", "[mixd][player]") {
    std::vector<Player::Item> items;
    REQUIRE(Player::parseQueue(R"([{"location":"C:/a.mp3","title":"A","artist":"X","duration_ms":1000},
                                   {"location":"server:music/b.flac"}, {"title":"no location"}, 5])",
                               items));
    REQUIRE(items.size() == 2);
    CHECK(items[0].title == "A");
    CHECK(items[0].durationMs == 1000);
    CHECK(items[1].location == "server:music/b.flac");
    std::vector<Player::Item> back;
    REQUIRE(Player::parseQueue(Player::queueJson(items), back));
    CHECK(back.size() == 2);
    CHECK(back[0].artist == "X");
    CHECK(Player::parseQueue("", back));
    CHECK(back.empty());
    CHECK_FALSE(Player::parseQueue("{\"x\":1}", back));
}

TEST_CASE("player plays local songs in order, pauses, skips and stops at the end", "[mixd][player]") {
    const auto dir = tempFolder("local");
    writeFile(dir / "a.wav", wavBytes(1.0, 440));
    writeFile(dir / "b.wav", wavBytes(1.0, 880));
    auto out = std::make_shared<PlayerOutput>();
    Player p(1, out, nullptr, [] {});
    std::vector<Player::Item> q;
    REQUIRE(Player::parseQueue(queueOf({(dir / "a.wav").string(), (dir / "missing.wav").string(), (dir / "b.wav").string()}), q));
    p.setQueue(q);
    CHECK(p.status().state == "stopped");
    CHECK(renderFor(*out, 50ms) == 0.0f);

    p.play();
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "playing"; }));
    auto s = p.status();
    CHECK(s.index == 1);
    CHECK(s.title == "a");
    CHECK(s.durationMs == 1000);
    CHECK(renderFor(*out, 30ms) > 0.2f);

    p.pause();
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "paused"; }));
    renderFor(*out, 20ms); // fade out
    CHECK(renderFor(*out, 30ms) == 0.0f);
    const auto pausedAt = p.status().positionMs;
    CHECK(p.status().positionMs == pausedAt);

    p.play();
    // the missing song is skipped; the second file plays, then the queue ends
    REQUIRE(renderUntil(*out, [&] { return p.status().index == 3; }));
    CHECK(p.status().title == "b");
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "stopped"; }));

    // repeat all wraps around; next skips
    p.setRepeat(Player::Repeat::All);
    p.play(3);
    REQUIRE(renderUntil(*out, [&] { return p.status().index == 3 && p.status().state == "playing"; }));
    p.next();
    REQUIRE(renderUntil(*out, [&] { return p.status().index == 1; }));
    p.seek(500);
    REQUIRE(renderUntil(*out, [&] { auto st = p.status(); return st.index == 1 && st.positionMs >= 500 && st.state == "playing"; }));
    p.stop();
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "stopped"; }));
    renderFor(*out, 20ms);
    CHECK(renderFor(*out, 30ms) == 0.0f);
}

TEST_CASE("player reads server songs through the media client and waits while it is signed out", "[mixd][player]") {
    mediaclient::FakeMediaServer fake;
    fake.addFile("music", "アルバム/01.wav", wavBytes(2.0, 440, 48000), R"({"title":"曲1"})");
    MediaServerLink link([] {});
    link.configure(true, fake.port());
    auto out = std::make_shared<PlayerOutput>();
    Player p(2, out, &link, [] {});
    std::vector<Player::Item> q;
    REQUIRE(Player::parseQueue(queueOf({"server:music/アルバム/01.wav"}), q));
    p.setQueue(q);
    p.play();
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "playing"; }));
    CHECK(p.status().title == "01");
    CHECK(renderFor(*out, 30ms) > 0.2f);
    CHECK(fake.fileRequests() > 0);
    p.stop();
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "stopped"; }));

    fake.setSignedIn(false);
    p.play(1);
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "waiting"; }));
    CHECK(link.status().state == MediaServerLink::State::SignedOut);
    fake.setSignedIn(true);
    link.checkSoon();
    REQUIRE(renderUntil(*out, [&] { return p.status().state == "playing"; }, 10s));
}

TEST_CASE("players and the media server behind the control server", "[mixd][player][integration]") {
    mediaclient::FakeMediaServer fake;
    fake.addFile("music", "アルバム/01.wav", wavBytes(2.0, 440, 48000), R"({"title":"曲1","artist":"歌手","duration":2.0})");
    fake.addFile("music", "アルバム/02.wav", wavBytes(2.0, 660, 48000));
    fake.addFile("music", "その他.wav", wavBytes(1.0, 660, 48000));

    asio::io_context io;
    proto::ParamStore store;
    Controller* ctlPtr = nullptr;
    control::ControlServer::Options opt;
    opt.port = 0;
    opt.onDelta = [&](const proto::Delta& d) {
        if (ctlPtr) ctlPtr->onDelta(d);
    };
    control::ControlServer server(io, store, opt);
    FakeBackend backend;
    Engine engine(nullptr);
    DeviceManager devices(backend, engine, {});
    Controller::Options co;
    co.verbose = false;
    co.statsInterval = 100ms;
    Controller ctl(io, server, devices, engine, nullptr, co);
    server.start();
    ctl.start(devices.enumerateNow());
    ctlPtr = &ctl;
    devices.start([&](const DeviceManager::State& s) { ctl.onDeviceState(s); });
    auto work = asio::make_work_guard(io);
    std::thread net([&] { io.run(); });

    control::ControlClient::Options o;
    o.port = server.port();
    o.clientName = "test";
    control::ControlClient client(o);
    REQUIRE(client.connect(3s));
    auto waitFor = [&](auto pred) {
        for (int i = 0; i < 200; ++i) {
            if (pred(client.tree())) return true;
            std::this_thread::sleep_for(50ms);
        }
        return false;
    };
    auto ok = [](const proto::Result& r) { return r.code == proto::ErrorCode::Ok; };
    auto json = [](const proto::Result& r) {
        auto j = mediaclient::parseJson(std::get<std::string>(r.value));
        REQUIRE(j);
        return *j;
    };

    CHECK(client.tree().getAs<std::string>("/media_server/state") == "off");
    CHECK(client.call("/media_server/roots").get().code == proto::ErrorCode::Conflict); // link off
    REQUIRE(ok(client.set({{"/media_server/port", std::int64_t{fake.port()}}, {"/media_server/enabled", true}}).get()));
    CHECK(waitFor([](const proto::ParamTree& t) { return t.getAs<std::string>("/media_server/state") == "ok"; }));

    auto roots = json(client.call("/media_server/roots").get());
    REQUIRE(roots.size() == 4);
    CHECK(roots[0]["root"].str() == "music");

    auto top = client.call("/media_server/list", {{"root", std::string("music")}}).get();
    REQUIRE(ok(top));
    auto list = json(top);
    CHECK(list["total"].num() == 2);
    auto inner = json(client.call("/media_server/list", {{"root", std::string("music")},
                                                         {"path", std::string("アルバム")},
                                                         {"offset", std::int64_t{1}},
                                                         {"count", std::int64_t{5}}})
                          .get());
    CHECK(inner["total"].num() == 2);
    REQUIRE(inner["items"].size() == 1);
    CHECK(inner["items"][0]["location"].str() == "server:music/アルバム/02.wav");
    CHECK(client.call("/media_server/list", {{"root", std::string("music")}, {"path", std::string("../x")}}).get().code ==
          proto::ErrorCode::BadRequest);
    auto found = json(client.call("/media_server/search", {{"q", std::string("01")}}).get());
    REQUIRE(found["items"].size() == 1);
    CHECK(found["items"][0]["path"].str() == "アルバム/01.wav");
    auto thumb = client.call("/media_server/thumb", {{"root", std::string("music")}, {"path", std::string("アルバム/01.wav")}}).get();
    REQUIRE(ok(thumb));
    CHECK_FALSE(std::get<std::string>(thumb.value).empty());
    CHECK(client.call("/media_server/list", {{"root", std::string("music")}, {"path", std::string("ない")}}).get().code ==
          proto::ErrorCode::NotFound);

    // a track mixes player 1
    REQUIRE(ok(client.set({{"/track/1/input/kind", std::string("player")}, {"/track/1/input/source", std::string("1")}}).get()));
    CHECK(waitFor([](const proto::ParamTree& t) { return t.getAs<std::string>("/track/1/input/state") == "ok"; }));

    // queue methods edit /player/1/queue
    REQUIRE(ok(client.call("/player/1/enqueue", {{"items", std::string("server:music/アルバム/02.wav")}}).get()));
    REQUIRE(ok(client.call("/player/1/enqueue", {{"items", std::string(R"([{"location":"server:music/アルバム/01.wav","title":"曲1"}])")},
                                                 {"at", std::int64_t{1}}})
                   .get()));
    CHECK(waitFor([](const proto::ParamTree& t) {
        std::vector<Player::Item> q;
        return Player::parseQueue(t.getAs<std::string>("/player/1/queue").value_or(""), q) && q.size() == 2 && q[0].title == "曲1";
    }));
    CHECK(client.call("/player/1/remove", {{"index", std::int64_t{5}}}).get().code == proto::ErrorCode::OutOfRange);
    CHECK(client.call("/player/9/play").get().code != proto::ErrorCode::Ok);

    REQUIRE(ok(client.call("/player/1/play").get()));
    CHECK(waitFor([](const proto::ParamTree& t) {
        return t.getAs<std::string>("/player/1/state") == "playing" && t.getAs<std::string>("/player/1/title") == "曲1" &&
               t.getAs<std::int64_t>("/player/1/position_ms").value_or(0) > 100;
    }));
    CHECK(client.tree().getAs<std::int64_t>("/player/1/index") == 1);
    CHECK(client.tree().getAs<std::int64_t>("/player/1/duration_ms") == 2000);
    REQUIRE(ok(client.call("/player/1/next").get()));
    CHECK(waitFor([](const proto::ParamTree& t) { return t.getAs<std::int64_t>("/player/1/index") == 2; }));
    REQUIRE(ok(client.call("/player/1/clear").get()));
    CHECK(waitFor([](const proto::ParamTree& t) {
        return t.getAs<std::string>("/player/1/state") == "stopped" && t.getAs<std::string>("/player/1/queue") == "[]";
    }));

    // sampler pads read server files whole
    REQUIRE(ok(client.set({{"/sampler/bank/1/pad/1/file", std::string("server:music/その他.wav")}}).get()));
    CHECK(waitFor([](const proto::ParamTree& t) {
        return t.getAs<std::string>("/sampler/bank/1/pad/1/state") == "ready" &&
               t.getAs<std::int64_t>("/sampler/bank/1/pad/1/duration_ms") == 1000;
    }));
    REQUIRE(ok(client.set({{"/sampler/bank/1/pad/3/file", std::string("server:music/ない.wav")}}).get()));
    CHECK(waitFor([](const proto::ParamTree& t) { return t.getAs<std::string>("/sampler/bank/1/pad/3/state") == "error"; }));

    // the client signed out: the state follows the next request; pads wait and load once it is back
    fake.setSignedIn(false);
    CHECK(client.call("/media_server/list", {{"root", std::string("music")}}).get().code == proto::ErrorCode::Conflict);
    CHECK(waitFor([](const proto::ParamTree& t) { return t.getAs<std::string>("/media_server/state") == "signed_out"; }));
    REQUIRE(ok(client.set({{"/sampler/bank/1/pad/2/file", std::string("server:music/アルバム/02.wav")}}).get()));
    CHECK(waitFor([](const proto::ParamTree& t) { return t.getAs<std::string>("/sampler/bank/1/pad/2/state") == "waiting"; }));
    fake.setSignedIn(true);
    REQUIRE(ok(client.call("/media_server/check").get()));
    CHECK(waitFor([](const proto::ParamTree& t) {
        return t.getAs<std::string>("/media_server/state") == "ok" && t.getAs<std::string>("/sampler/bank/1/pad/2/state") == "ready";
    }));

    client.disconnect();
    ctl.stop();
    server.stop();
    work.reset();
    net.join();
    devices.stop();
}
