#include "CBTEngine.h"
#include "ConnectionActivity.h"

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>

#include <boost/property_tree/json_parser.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/create_torrent.hpp>
#include <libtorrent/load_torrent.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/write_resume_data.hpp>

namespace fs = std::filesystem;
namespace lt = libtorrent;
namespace pt = boost::property_tree;
using namespace std::chrono_literals;
using Engine = std::unique_ptr<CBTEngine, decltype(&cbt_engine_destroy)>;

void checkUploadInterop(const fs::path &root);

namespace
{
    void require(bool condition, const std::string &message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    template <typename Function>
    void call(Function function)
    {
        char *error = nullptr;
        const int result = function(&error);
        const std::string message = error ? error : "Engine call failed without an error";
        cbt_string_free(error);
        require(result == 1, message);
    }

    Engine create(const fs::path &profile)
    {
        char *error = nullptr;
        Engine engine(cbt_engine_create(profile.c_str(), &error), cbt_engine_destroy);
        const std::string message = error ? error : "Engine creation failed";
        cbt_string_free(error);
        require(engine != nullptr, message);
        return engine;
    }

    pt::ptree snapshot(CBTEngine *engine)
    {
        char *json = cbt_engine_snapshot_json(engine);
        require(json != nullptr, "Snapshot allocation failed");
        std::istringstream stream(json);
        cbt_string_free(json);
        pt::ptree result;
        pt::read_json(stream, result);
        return result;
    }

    pt::ptree settings(CBTEngine *engine)
    {
        char *json = cbt_engine_settings_json(engine);
        require(json != nullptr, "Settings snapshot failed");
        std::istringstream stream(json);
        cbt_string_free(json);
        pt::ptree result;
        pt::read_json(stream, result);
        return result;
    }

    void apply(CBTEngine *engine, const char *json)
    {
        call([&](char **error) { return cbt_engine_apply_settings(engine, json, error); });
    }

    template <typename Predicate>
    pt::ptree waitFor(CBTEngine *engine, Predicate predicate, std::chrono::seconds timeout = 20s)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            pt::ptree state = snapshot(engine);
            if (predicate(state))
                return state;
            std::this_thread::sleep_for(100ms);
        }
        std::ostringstream state;
        pt::write_json(state, snapshot(engine), false);
        throw std::runtime_error("Engine state timeout: " + state.str());
    }

    const pt::ptree &firstTorrent(const pt::ptree &state)
    {
        const auto &torrents = state.get_child("torrents");
        require(torrents.size() == 1, "Expected exactly one torrent");
        return torrents.front().second;
    }

    std::set<std::string> trackerURLs(const pt::ptree &state)
    {
        std::set<std::string> result;
        const auto &trackers = firstTorrent(state).get_child("trackers");
        for (const auto &tracker : trackers)
            result.insert(tracker.second.get<std::string>("url"));
        require(result.size() == trackers.size(), "Duplicate trackers on a task");
        return result;
    }

    std::string readFile(const fs::path &path)
    {
        std::ifstream input(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(input), {});
    }

    void checkConnectionActivity(const fs::path &root)
    {
        NativeEngine::ConnectionActivity history;
        const lt::time_point start {};
        history.disconnected(start, 1, true);
        history.disconnected(start + 1s, 1, true);
        history.disconnected(start + 2s, 2, false);
        require(history.cooling() == 1 && history.totals().failures == 2 && history.totals().disconnects == 3,
            "Repeated failures must count events but not duplicate cooling endpoints");
        history.connected(1);
        require(history.cooling() == 0, "Reconnected endpoint still cooling");
        history.disconnected(start + 3s, 3, true);
        history.expire(start + 62s, 120s);
        require(history.totals().disconnects == 1 && history.cooling() == 1, "Incorrect rolling minute");
        history.expire(start + 123s, 120s);
        require(history.empty(), "Connection history did not expire");

        // A kernel listener accepts the TCP connection without responding to the BT handshake.
        const int listener = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in local {};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(local);
        require(listener >= 0 && ::bind(listener, reinterpret_cast<sockaddr *>(&local), length) == 0
            && ::getsockname(listener, reinterpret_cast<sockaddr *>(&local), &length) == 0
            && ::listen(listener, 2) == 0, "Cannot prepare silent loopback peer");
        auto client = create(root / "timeout-profile");
        apply(client.get(), R"({"queueEnabled":false,"transportMode":1,"encryptionMode":2,"handshakeTimeout":1})");
        call([&](char **error)
        {
            return cbt_engine_add(client.get(), "magnet:?xt=urn:btih:aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                root.c_str(), 0, error);
        });
        const auto id = firstTorrent(snapshot(client.get())).get<std::string>("id");
        call([&](char **error)
        {
            return cbt_engine_connect_peer(client.get(), id.c_str(), "127.0.0.1", ntohs(local.sin_port), error);
        });
        waitFor(client.get(), [](const pt::ptree &state)
        {
            const auto &task = firstTorrent(state);
            return task.get_child("connections").empty() && task.get<int>("connectionActivity.failures") == 1
                && task.get<int>("connectionActivity.disconnects") == 1 && task.get<int>("connectionActivity.coolingEstimate") == 1;
        }, 10s);
        ::close(listener);
        std::cout << "PASS: handshake timeout released peer, rolling disconnect counts and cooldown estimate\n";
    }
}

int main()
{
    fs::path root;
    try
    {
        // No tracker, DHT, local discovery or router traffic: both peers bind loopback.
        ::setenv("CBT_ENGINE_LOCAL_ONLY", "1", 1);
        char temporary[] = "/tmp/cbittorrent-engine-test.XXXXXX";
        require(::mkdtemp(temporary) != nullptr, "Cannot create test directory");
        root = temporary;
        checkConnectionActivity(root);
        fs::create_directories(root / "seed");
        std::string payload(512 * 1024, '\0');
        for (size_t i = 0; i < payload.size(); ++i)
            payload[i] = static_cast<char>((i * 37 + i / 251) % 256);
        {
            std::ofstream file(root / "seed/payload.bin", std::ios::binary);
            file.write(payload.data(), payload.size());
        }
        lt::create_torrent torrent({lt::create_file_entry("payload.bin", payload.size())}, 16 * 1024);
        lt::set_piece_hashes(torrent, (root / "seed").string());
        std::vector<char> torrentBytes;
        lt::bencode(std::back_inserter(torrentBytes), torrent.generate());
        const fs::path torrentPath = root / "fixture.torrent";
        {
            std::ofstream file(torrentPath, std::ios::binary);
            file.write(torrentBytes.data(), torrentBytes.size());
        }
        // Tracker policy uses paused tasks and loopback addresses, never public trackers.
        {
            torrent.add_tracker("http://127.0.0.1:9/original");
            std::vector<char> trackedBytes;
            lt::bencode(std::back_inserter(trackedBytes), torrent.generate());
            const fs::path trackedPath = root / "tracked.torrent";
            {
                std::ofstream file(trackedPath, std::ios::binary);
                file.write(trackedBytes.data(), trackedBytes.size());
            }
            char *failure = nullptr;
            Engine tracked(cbt_engine_create_configured((root / "tracker-profile").c_str(),
                R"({"autoAddTrackers":true,"defaultTrackers":" http://127.0.0.1:9/original \n\nudp://127.0.0.1:9/added\nudp://127.0.0.1:9/added"})",
                &failure), cbt_engine_destroy);
            require(tracked != nullptr, failure ? failure : "Tracker session creation failed");
            cbt_string_free(failure);
            call([&](char **error) { return cbt_engine_add(tracked.get(), trackedPath.c_str(), (root / "tracked").c_str(), 1, error); });
            const std::set<std::string> initial {"http://127.0.0.1:9/original", "udp://127.0.0.1:9/added"};
            require(trackerURLs(snapshot(tracked.get())) == initial, "Automatic trackers lost original torrent trackers or duplicates were added");
            apply(tracked.get(), R"({"autoAddTrackers":false,"defaultTrackers":"https://127.0.0.1:9/manual"})");
            require(trackerURLs(snapshot(tracked.get())) == initial, "Saving settings retroactively modified existing trackers");
            int changed = -1;
            call([&](char **error) { return cbt_engine_apply_default_trackers(tracked.get(), &changed, error); });
            require(changed == 1, "Explicit tracker operation did not report the changed task");
            const std::set<std::string> expanded {"http://127.0.0.1:9/original", "udp://127.0.0.1:9/added", "https://127.0.0.1:9/manual"};
            require(trackerURLs(snapshot(tracked.get())) == expanded, "Explicit append replaced an existing tracker");
            call([&](char **error) { return cbt_engine_apply_default_trackers(tracked.get(), &changed, error); });
            require(changed == 0 && trackerURLs(snapshot(tracked.get())) == expanded, "Applying trackers twice was not idempotent");
            call([&](char **error) { return cbt_engine_save(tracked.get(), error); });
            tracked.reset();
            failure = nullptr;
            tracked = Engine(cbt_engine_create_configured((root / "tracker-profile").c_str(),
                R"({"autoAddTrackers":true,"defaultTrackers":"http://127.0.0.1:9/future"})", &failure), cbt_engine_destroy);
            require(tracked != nullptr, failure ? failure : "Tracker restoration failed");
            cbt_string_free(failure);
            require(trackerURLs(snapshot(tracked.get())) == expanded, "Tracker restoration lost appended entries or added new defaults to an existing task");
            tracked.reset();
            tracked = create(root / "tracker-magnet-profile");
            apply(tracked.get(), R"({"autoAddTrackers":true,"defaultTrackers":"http://127.0.0.1:9/future"})");
            const std::string trackedMagnet = "magnet:?xt=urn:btih:0123456789012345678901234567890123456789&tr=http%3A%2F%2F127.0.0.1%3A9%2Foriginal";
            call([&](char **error) { return cbt_engine_add(tracked.get(), trackedMagnet.c_str(), (root / "tracked-magnet").c_str(), 1, error); });
            require(trackerURLs(snapshot(tracked.get())) == std::set<std::string>{"http://127.0.0.1:9/original", "http://127.0.0.1:9/future"}, "Magnet tracker defaults were not appended");
            tracked.reset();
            tracked = create(root / "tracker-disabled-profile");
            apply(tracked.get(), R"({"autoAddTrackers":false,"defaultTrackers":"http://127.0.0.1:9/future"})");
            call([&](char **error) { return cbt_engine_add(tracked.get(), trackedMagnet.c_str(), (root / "tracked-disabled").c_str(), 1, error); });
            require(trackerURLs(snapshot(tracked.get())) == std::set<std::string>{"http://127.0.0.1:9/original"}, "Disabled automatic trackers modified a new task");
            for (const char *invalid : {R"({"autoAddTrackers":1})", R"({"defaultTrackers":[]})", R"({"defaultTrackers":"file:///tmp/tracker"})",
                R"({"defaultTrackers":"http://127.0.0.1:0/announce"})", R"({"defaultTrackers":"http://127.0.0.1:65536/announce"})",
                R"({"defaultTrackers":"http://127.0.0.1:abc/announce"})", R"({"defaultTrackers":"http:///announce"})",
                R"({"defaultTrackers":"http://127.0.0.1/a b"})", R"({"defaultTrackers":"http://127.0.0.1/\u0000announce"})"})
            {
                failure = nullptr;
                require(cbt_engine_apply_settings(tracked.get(), invalid, &failure) == 0, "Malformed tracker settings accepted");
                cbt_string_free(failure);
            }
            require(settings(tracked.get()).get<std::string>("defaultTrackers") == "http://127.0.0.1:9/future", "Rejected Tracker settings mutated saved configuration");
        }
        Engine seed = create(root / "seed-profile");
        Engine download = create(root / "download-profile");
        const auto defaults = settings(seed.get()).get_child("effective");
        require(defaults.get<int>("connectionSpeed") == 5 && defaults.get<int>("peerConnectTimeout") == 8
            && defaults.get<int>("handshakeTimeout") == 6 && defaults.get<int>("minReconnectTime") == 120
            && defaults.get<int>("maxFailCount") == 2 && defaults.get<int>("inactivityTimeout") == 120
            && defaults.get<int>("torrentConnectBoost") == 0 && defaults.get<bool>("closeRedundantConnections"),
            "Incorrect connection policy defaults");
        require(!settings(seed.get()).get<bool>("effective.seedingOutgoingConnections"),
            "New sessions must disable outgoing seed connections");
        apply(download.get(), R"({"downloadLimitKB":128,"uploadLimitKB":64,"maxConnections":32,
            "maxConnectionsPerTorrent":8,"uploadSlots":4,"queueEnabled":false,"maxActiveDownloads":2,
            "maxActiveUploads":3,"maxActiveTorrents":4,"enableDHT":true,"enableLSD":true,
            "enableUPnP":true,"enableNATPMP":true,"enablePeX":false,"transportMode":1,
            "encryptionMode":1,"sequentialDownloads":true,"proxyType":1,"proxyHost":"127.0.0.1","proxyPort":1080})");
        const auto applied = settings(download.get());
        require(applied.get<int>("effective.downloadRateLimit") == 128 * 1024, "Download rate setting not applied");
        require(applied.get<int>("effective.uploadRateLimit") == 64 * 1024, "Upload rate setting not applied");
        require(applied.get<int>("effective.connectionsLimit") == 32, "Connection cap not applied");
        require(applied.get<int>("effective.uploadSlots") == 4, "Upload slots not applied");
        require(applied.get<int>("effective.activeDownloads") == -1, "Disabled queue still limits downloads");
        require(applied.get<bool>("effective.incomingTCP") && !applied.get<bool>("effective.incomingUTP"), "Transport mode not applied");
        require(applied.get<int>("effective.encryptionPolicy") == 0, "Required encryption not applied");
        require(!applied.get<bool>("effective.enableDHT") && !applied.get<bool>("effective.enableLSD")
            && !applied.get<bool>("effective.enableUPnP") && !applied.get<bool>("effective.enableNATPMP")
            && applied.get<int>("effective.proxyType") == 0
            && applied.get<std::string>("effective.listenInterfaces") == "127.0.0.1:0",
            "Settings bypassed loopback-only test isolation");
        char *settingsError = nullptr;
        require(cbt_engine_apply_settings(download.get(), R"({"downloadLimitKB":7,"listenPort":65536})", &settingsError) == 0,
            "Invalid settings were accepted");
        require(settingsError != nullptr, "Settings rejection omitted its reason");
        cbt_string_free(settingsError);
        require(settings(download.get()).get<int>("effective.downloadRateLimit") == 128 * 1024,
            "Invalid settings partially changed the engine");
        for (const char *invalid : {R"({"queueEnabled":"true"})", R"({"maxConnectionsPerTorrent":1})",
            R"({"seedingOutgoingConnections":1})",
            R"({"connectionSpeed":0})", R"({"handshakeTimeout":121})", R"({"minReconnectTime":0})",
            R"({"maxFailCount":11})", R"({"inactivityTimeout":3601})", R"({"closeRedundantConnections":1})",
            R"({"proxyType":1,"proxyHost":"https://example.invalid"})", R"({"seedRatioLimit":-1})", R"({"peerConnectTimeout":0})", R"({"uploadSlotsPerTorrent":-1})", R"({"anonymousMode":1})"})
        {
            settingsError = nullptr;
            require(cbt_engine_apply_settings(download.get(), invalid, &settingsError) == 0, "Malformed settings were accepted");
            cbt_string_free(settingsError);
        }
        apply(download.get(), R"({"downloadLimitKB":0,"uploadLimitKB":0,"proxyType":0})");
        call([&](char **error) { return cbt_engine_add(seed.get(), torrentPath.c_str(), (root / "seed").c_str(), 0, error); });
        const auto seedState = waitFor(seed.get(), [](const pt::ptree &state)
        {
            return firstTorrent(state).get<std::string>("state") == "seeding" && state.get<int>("listenPort") > 0;
        });
        const int seedPort = seedState.get<int>("listenPort");
        apply(seed.get(), R"({"seedingOutgoingConnections":true})");
        require(settings(seed.get()).get<bool>("effective.seedingOutgoingConnections"),
            "Outgoing seed connections could not be enabled at runtime");
        apply(seed.get(), R"({"seedingOutgoingConnections":false})");
        const auto passive = settings(seed.get());
        require(!passive.get<bool>("effective.seedingOutgoingConnections")
            && passive.get<bool>("effective.incomingTCP") && passive.get<bool>("effective.incomingUTP"),
            "Disabling outgoing seed connections must still allow incoming peers");
        const auto params = lt::load_torrent_file(torrentPath.string());
        // v1-only magnet for a hybrid torrent exercises stable IDs after metadata arrives.
        const std::string magnet = std::regex_replace(lt::make_magnet_uri(params), std::regex("&xt=urn:btmh:[^&]*"), "");
        // Preview must fetch real magnet metadata without any payload or persistence.
        {
            auto preview = create(root / "preview-profile");
            char *previewID = nullptr;
            call([&](char **error) { return cbt_engine_prepare_metadata(preview.get(), magnet.c_str(), &previewID, error); });
            const std::string pendingID(previewID);
            cbt_string_free(previewID);
            require(snapshot(preview.get()).get_child("torrents").empty(), "Preview leaked into task list");
            call([&](char **error) { return cbt_engine_connect_peer(preview.get(), pendingID.c_str(), "127.0.0.1", seedPort, error); });
            auto detail = [&]()
            {
                char *json = cbt_engine_detail_json(preview.get(), pendingID.c_str());
                require(json != nullptr, "Preview detail unavailable");
                std::istringstream stream(json);
                cbt_string_free(json);
                pt::ptree value;
                pt::read_json(stream, value);
                return firstTorrent(value);
            };
            const auto deadline = std::chrono::steady_clock::now() + 20s;
            while (!detail().get<bool>("metadataReady") && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(100ms);
            require(detail().get<bool>("metadataReady"), "Magnet preview failed to retrieve metadata");
            require(detail().get<int64_t>("totalSize") == static_cast<int64_t>(payload.size()), "Preview total size must include deselected payload");
            require(detail().get_child("files").size() == 1, "Preview omitted file list");
            apply(preview.get(), R"({"queueEnabled":true})");
            std::this_thread::sleep_for(1500ms);
            require(snapshot(preview.get()).get<int64_t>("totalDownloaded") == 0, "Preview downloaded payload before confirmation");
            call([&](char **error) { return cbt_engine_save(preview.get(), error); });
            require(fs::is_empty(root / "preview-profile/ResumeData"), "Unconfirmed preview persisted");
            call([&](char **error) { return cbt_engine_confirm_metadata(preview.get(), pendingID.c_str(), (root / "preview-confirmed").c_str(), 1, error); });
            require(firstTorrent(snapshot(preview.get())).get<std::string>("state") == "paused", "Confirmation ignored add-paused");
            require(firstTorrent(snapshot(preview.get())).get<std::string>("savePath") == (root / "preview-confirmed").string(), "Confirmation used temporary destination");
            preview.reset();
            preview = create(root / "preview-profile");
            require(!snapshot(preview.get()).get_child("torrents").empty(), "Confirmed task did not persist");
            auto cancelled = create(root / "cancelled-preview-profile");
            previewID = nullptr;
            call([&](char **error) { return cbt_engine_prepare_metadata(cancelled.get(), torrentPath.c_str(), &previewID, error); });
            call([&](char **error) { return cbt_engine_cancel_metadata(cancelled.get(), previewID, error); });
            cbt_string_free(previewID);
            cancelled.reset();
            cancelled = create(root / "cancelled-preview-profile");
            require(snapshot(cancelled.get()).get_child("torrents").empty(), "Cancelled preview restored after restart");
        }
        call([&](char **error) { return cbt_engine_add(download.get(), magnet.c_str(), (root / "download").c_str(), 0, error); });
        const std::string id = firstTorrent(snapshot(download.get())).get<std::string>("id");
        const auto taskSettings = settings(download.get()).get_child("torrents").front().second;
        require(taskSettings.get<bool>("sequentialDownloads") && !taskSettings.get<bool>("enablePeX")
            && !taskSettings.get<bool>("autoManaged") && taskSettings.get<int>("maxConnections") == 8,
            "New torrent did not receive global torrent settings");
        apply(download.get(), R"({"uploadSlotsPerTorrent":3,"peerConnectTimeout":22,"anonymousMode":true,
            "connectionSpeed":7,"handshakeTimeout":9,"minReconnectTime":90,"maxFailCount":4,
            "inactivityTimeout":180,"closeRedundantConnections":false})");
        const auto connectionSettings = settings(download.get());
        require(connectionSettings.get<int>("effective.peerConnectTimeout") == 22
            && connectionSettings.get<int>("effective.connectionSpeed") == 7
            && connectionSettings.get<int>("effective.handshakeTimeout") == 9
            && connectionSettings.get<int>("effective.minReconnectTime") == 90
            && connectionSettings.get<int>("effective.maxFailCount") == 4
            && connectionSettings.get<int>("effective.inactivityTimeout") == 180
            && !connectionSettings.get<bool>("effective.closeRedundantConnections")
            && connectionSettings.get<bool>("effective.anonymousMode")
            && connectionSettings.get_child("torrents").front().second.get<int>("uploadSlots") == 3,
            "Connection settings did not reach the live engine");
        apply(download.get(), R"({"anonymousMode":false})");
        // Keep a real peer observable across polling intervals on fast loopback.
        apply(seed.get(), R"({"uploadLimitKB":64})");
        bool sawConnection = false;
        int attempt = 0;
        const auto completed = waitFor(download.get(), [&](const pt::ptree &state)
        {
            if (++attempt % 10 == 1)
                call([&](char **error) { return cbt_engine_connect_peer(download.get(), id.c_str(), "127.0.0.1", seedPort, error); });
            for (const auto &entry : firstTorrent(state).get_child("connections"))
            {
                const auto &peer = entry.second;
                require(peer.get<std::string>("address") == "127.0.0.1" && peer.get<int>("port") == seedPort,
                    "Connection endpoint does not match the loopback peer");
                require(peer.get<int64_t>("downloadRate") >= 0 && peer.get<int64_t>("uploaded") >= 0,
                    "Invalid connection transfer counters");
                require(peer.get<std::string>("transport") == "TCP" || peer.get<std::string>("transport") == "µTP",
                    "Missing connection transport");
                sawConnection = true;
            }
            return firstTorrent(state).get<std::string>("state") == "seeding";
        }, 45s);
        require(sawConnection, "No connection projection was observed during loopback transfer");
        require(firstTorrent(completed).get<int>("connectionActivity.globalConnections") >= 0
            && firstTorrent(completed).get<int>("connectionActivity.globalLimit") == 32
            && firstTorrent(completed).get<int>("connectionActivity.limit") == 8, "Missing connection usage or limits");
        require(firstTorrent(completed).get<std::string>("id") == id, "Torrent ID changed after metadata acquisition");
        require(firstTorrent(completed).get<int64_t>("downloaded") == static_cast<int64_t>(payload.size()), "Downloaded byte count mismatch");
        waitFor(download.get(), [&](const pt::ptree &state)
        {
            return state.get<int64_t>("totalDownloaded") >= static_cast<int64_t>(payload.size());
        });
        auto readSnapshot = [](char *json)
        {
            require(json != nullptr, "Snapshot allocation failed");
            std::istringstream stream(json);
            cbt_string_free(json);
            pt::ptree result;
            pt::read_json(stream, result);
            return result;
        };
        const auto lightweight = readSnapshot(cbt_engine_summary_json(download.get()));
        require(firstTorrent(lightweight).get_child("connections").empty(), "Summary unexpectedly enumerates peer details");
        require(firstTorrent(lightweight).get_child("files").empty(), "Summary unexpectedly includes file details");
        require(firstTorrent(lightweight).get_child("trackers").empty(), "Summary unexpectedly includes tracker details");
        const auto detail = readSnapshot(cbt_engine_detail_json(download.get(), id.c_str()));
        require(firstTorrent(detail).get<std::string>("id") == id && !firstTorrent(detail).get_child("files").empty(),
            "On-demand detail did not return the requested task files");
        call([&](char **error) { return cbt_engine_pause(download.get(), id.c_str(), error); });
        call([&](char **error) { return cbt_engine_set_file_priority(download.get(), id.c_str(), 0, 7, error); });
        apply(download.get(), R"({"queueEnabled":true,"maxActiveDownloads":2,"maxActiveUploads":3,"maxActiveTorrents":4})");
        require(firstTorrent(snapshot(download.get())).get<std::string>("state") == "paused", "Changing queue settings resumed an explicitly paused task");
        require(settings(download.get()).get<int>("effective.activeDownloads") == 2, "Enabled queue limit not applied");
        apply(download.get(), R"({"queueEnabled":false})");
        require(firstTorrent(snapshot(download.get())).get<std::string>("state") == "paused", "Disabling queue resumed an explicitly paused task");
        // Force resume-file writes to fail, then verify dirty-only retry actually writes state.
        const fs::path resumeDirectory = root / "download-profile/ResumeData";
        const fs::path savedResumeDirectory = root / "download-profile/ResumeData-backup";
        fs::rename(resumeDirectory, savedResumeDirectory);
        { std::ofstream blocker(resumeDirectory); blocker << "not a directory"; }
        char *saveError = nullptr;
        require(cbt_engine_flush(download.get(), &saveError) == 0, "Resume write failure was reported as success");
        cbt_string_free(saveError);
        readSnapshot(cbt_engine_detail_json(download.get(), id.c_str()));
        require(!readSnapshot(cbt_engine_summary_json(download.get())).get_child("errors").empty(),
            "Detail polling consumed a global persistence error");
        fs::remove(resumeDirectory);
        fs::rename(savedResumeDirectory, resumeDirectory);
        fs::remove(resumeDirectory / (id + ".fastresume"));
        call([&](char **error) { return cbt_engine_flush(download.get(), error); });
        require(fs::is_regular_file(resumeDirectory / (id + ".fastresume")), "Dirty retry did not recreate persisted state");
        cbt_engine_release(download.release());
        require(readFile(root / "download/payload.bin") == payload, "Downloaded payload differs from the seed");
        char *creationError = nullptr;
        download = Engine(cbt_engine_create_configured((root / "download-profile").c_str(),
            R"({"queueEnabled":false,"enablePeX":false,"sequentialDownloads":true,"maxConnectionsPerTorrent":8,"downloadLimitKB":22,"seedingOutgoingConnections":true})",
            &creationError), cbt_engine_destroy);
        require(download != nullptr, creationError ? creationError : "Configured session creation failed");
        cbt_string_free(creationError);
        const auto startupSettings = settings(download.get());
        require(startupSettings.get<bool>("effective.seedingOutgoingConnections"), "Startup seed policy was not applied");
        require(startupSettings.get<int>("effective.downloadRateLimit") == 22 * 1024, "Startup rate limit was not applied");
        require(startupSettings.get_child("torrents").front().second.get<bool>("sequentialDownloads")
            && !startupSettings.get_child("torrents").front().second.get<bool>("enablePeX"), "Restored torrent did not receive startup settings");
        const auto restored = waitFor(download.get(), [](const pt::ptree &state)
        {
            return firstTorrent(state).get<std::string>("state") == "paused";
        });
        require(firstTorrent(restored).get<std::string>("id") == id, "Restored torrent ID changed");
        require(restored.get<int64_t>("historicalDownloaded") >= static_cast<int64_t>(payload.size()), "Restart lost historical traffic");
        require(restored.get<int64_t>("totalDownloaded") == 0, "New session inherited previous session traffic");
        require(firstTorrent(restored).get_child("files").front().second.get<int>("priority") == 7, "File priority was not restored");
        char *error = nullptr;
        require(cbt_engine_add(download.get(), torrentPath.c_str(), (root / "download").c_str(), 0, &error) == 0, "Duplicate torrent was accepted");
        require(error != nullptr, "Duplicate torrent failure was not explained");
        cbt_string_free(error);
        call([&](char **failure) { return cbt_engine_resume(download.get(), id.c_str(), failure); });
        waitFor(download.get(), [](const pt::ptree &state) { return firstTorrent(state).get<std::string>("state") == "seeding"; });
        call([&](char **failure) { return cbt_engine_remove(download.get(), id.c_str(), 0, failure); });
        call([&](char **failure) { return cbt_engine_save(download.get(), failure); });
        download.reset();
        download = create(root / "download-profile");
        const auto retainedHistory = snapshot(download.get()).get<int64_t>("historicalDownloaded");
        require(retainedHistory == restored.get<int64_t>("historicalDownloaded"), "Task removal lost or double-counted history");
        require(snapshot(download.get()).get_child("torrents").empty(), "Removed torrent returned after restart");
        require(readFile(root / "download/payload.bin") == payload, "Keep-files removal deleted data");
        require(settings(download.get()).get<int>("bookkeeping.identities") == 0
            && settings(download.get()).get<int>("bookkeeping.lookupEntries") == 0,
            "Removed task retained its identity indexes");
        require(cbt_engine_detail_json(download.get(), id.c_str()) == nullptr, "Removed task still returned details");
        require(snapshot(download.get()).get_child("errors").empty(), "Stale detail request created a global error");
        error = nullptr;
        require(cbt_engine_add(download.get(), "magnet:?xt=urn:btih:not-a-valid-hash", (root / "download").c_str(), 0, &error) == 0,
            "Invalid magnet was accepted");
        require(error != nullptr, "Invalid magnet failure was not explained");
        cbt_string_free(error);
        require(snapshot(download.get()).get_child("torrents").empty(), "Invalid magnet created a task");
        apply(download.get(), R"({"preallocateFiles":true,"sequentialDownloads":true})");
        call([&](char **failure) { return cbt_engine_add(download.get(), torrentPath.c_str(), (root / "download").c_str(), 1, failure); });
        require(settings(download.get()).get_child("torrents").front().second.get<bool>("preallocateFiles"), "New torrent did not preallocate files");
        const std::string deletionID = firstTorrent(snapshot(download.get())).get<std::string>("id");
        call([&](char **failure) { return cbt_engine_remove(download.get(), deletionID.c_str(), 1, failure); });
        waitFor(download.get(), [&](const pt::ptree &state)
        {
            return state.get_child("torrents").empty() && !fs::exists(root / "download/payload.bin");
        });
        call([&](char **failure) { return cbt_engine_save(download.get(), failure); });
        download.reset();
        download = create(root / "download-profile");
        require(snapshot(download.get()).get_child("torrents").empty(), "Deleted torrent returned after restart");
        waitFor(seed.get(), [&](const pt::ptree &state)
        {
            return state.get<int64_t>("totalUploaded") >= static_cast<int64_t>(payload.size());
        });
        apply(seed.get(), R"({"seedRatioLimit":0.5})");
        waitFor(seed.get(), [](const pt::ptree &state) { return firstTorrent(state).get<std::string>("state") == "paused"; });
        call([&](char **failure) { return cbt_engine_save(seed.get(), failure); });
        const std::string seedID = firstTorrent(seedState).get<std::string>("id");
        const fs::path persistedResume = root / "seed-profile/ResumeData" / (seedID + ".fastresume");
        fs::create_directories(root / "recovered-profile/ResumeData");
        fs::copy_file(persistedResume, root / "recovered-profile/ResumeData" / persistedResume.filename());
        call([&](char **failure) { return cbt_engine_remove(seed.get(), seedID.c_str(), 0, failure); });
        const auto removedSeed = waitFor(seed.get(), [](const pt::ptree &state) { return state.get_child("torrents").empty(); });
        require(removedSeed.get<int64_t>("totalUploaded") >= static_cast<int64_t>(payload.size()), "Removing task reset session traffic counters");
        seed.reset();
        seed = create(root / "recovered-profile");
        require(firstTorrent(snapshot(seed.get())).get<std::string>("state") == "paused", "Seeding-limit stop decision was not persisted");
        require(snapshot(seed.get()).get<int64_t>("totalUploaded") == 0, "Restarted session inherited old traffic counters");
        seed.reset();

        // Restore accumulated completed-task time instead of making the test sleep a minute.
        // finished_time includes selected-file completion, matching the UI's seeding state.
        const fs::path recoveryResume = root / "recovered-profile/ResumeData" / persistedResume.filename();
        const std::string resumeBytes = readFile(recoveryResume);
        lt::error_code resumeError;
        auto resumeParams = lt::read_resume_data(lt::span<char const>(resumeBytes.data(), resumeBytes.size()), resumeError);
        require(!resumeError, "Could not decode saved task fixture");
        resumeParams.finished_time = 120;
        resumeParams.seeding_time = 0;
        resumeParams.flags &= ~lt::torrent_flags::paused;
        resumeParams.flags |= lt::torrent_flags::auto_managed;
        const auto timedResume = lt::write_resume_data_buf(resumeParams);
        {
            std::ofstream output(recoveryResume, std::ios::binary | std::ios::trunc);
            output.write(timedResume.data(), timedResume.size());
        }
        creationError = nullptr;
        seed = Engine(cbt_engine_create_configured((root / "recovered-profile").c_str(),
            R"({"seedTimeLimitMinutes":1})", &creationError), cbt_engine_destroy);
        require(seed != nullptr, creationError ? creationError : "Timed session creation failed");
        cbt_string_free(creationError);
        waitFor(seed.get(), [](const pt::ptree &state) { return firstTorrent(state).get<std::string>("state") == "paused"; });
        // Legacy migration reads resume counters once, not file sizes.
        download.reset();
        seed.reset();
        const auto migrationProfile = root / "migration-profile";
        fs::create_directories(migrationProfile / "ResumeData");
        lt::add_torrent_params legacy = lt::load_torrent_file(torrentPath.string());
        legacy.save_path = (root / "download").string();
        legacy.total_downloaded = 400;
        legacy.total_uploaded = 100;
        legacy.flags |= lt::torrent_flags::paused;
        legacy.flags &= ~lt::torrent_flags::auto_managed;
        const auto legacyBytes = lt::write_resume_data_buf(legacy);
        std::ofstream legacyFile(migrationProfile / "ResumeData/legacy.fastresume", std::ios::binary);
        legacyFile.write(legacyBytes.data(), legacyBytes.size());
        legacyFile.close();
        auto migrated = create(migrationProfile);
        require(snapshot(migrated.get()).get<int64_t>("historicalDownloaded") == 400, "Legacy download migration incorrect");
        require(snapshot(migrated.get()).get<int64_t>("historicalUploaded") == 100, "Legacy upload migration incorrect");
        migrated.reset();
        migrated = create(migrationProfile);
        require(snapshot(migrated.get()).get<int64_t>("historicalUploaded") == 100, "Migration counted twice");
        migrated.reset();
        std::ofstream(migrationProfile / "statistics.json") << "corrupt";
        char *statisticsError = nullptr;
        auto invalid = cbt_engine_create(migrationProfile.c_str(), &statisticsError);
        require(invalid == nullptr && statisticsError != nullptr, "Corrupt history silently reset");
        cbt_string_free(statisticsError);
        require(readFile(migrationProfile / "statistics.json") == "corrupt", "Corrupt history overwritten");
        download.reset();
        seed.reset();
        checkUploadInterop(root / "upload-comparison");
        fs::remove_all(root);
        std::cout << "PASS: loopback hybrid magnet metadata and payload transfer; stable IDs; pause/priority resume persistence; duplicate and invalid magnet rejection; resume; keep-files and delete-files removal survive restart; cumulative session traffic; validated settings apply/readback; startup settings; paused-task preservation; seeding ratio/time limits; tracker validation, automatic append, manual append, de-duplication and restart persistence; lightweight summaries; on-demand details; identity cleanup; dirty-save failure retry\n";
        return 0;
    }
    catch (const std::exception &error)
    {
        std::cerr << "FAIL: " << error.what() << "\nArtifacts: " << root << '\n';
        return 1;
    }
}
