#ifdef HAVE_CATCH2_CATCH_ALL_HPP
#include <catch2/catch_all.hpp>
#elif HAVE_CATCH2_CATCH_HPP
#include <catch2/catch.hpp>
#elif HAVE_CATCH_CATCH_HPP
#include <catch/catch.hpp>
#elif HAVE_CATCH_HPP
#include <catch.hpp>
#else
#error No catch header
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "fss-client-ssl.hpp"
#include "fss-transport.hpp"
#include "test_helpers.hpp"

/* todo/66: the client used to fan a message out over its servers with a serial
 * loop of blocking sends on the caller's thread, so a server that completed
 * TLS and then stopped reading stalled telemetry to every healthy server
 * behind it for a whole TCP_USER_TIMEOUT (30 s by default). Each server now
 * owns an outbound worker; these cases pin that one wedged server can only
 * stall itself, that the per-connection id stamp (the todo/12 C8 invariant)
 * survives the fan-out becoming concurrent, and that a backlogged queue sheds
 * its oldest telemetry instead of growing. */

namespace {

namespace fss = flight_safety_system;

/* Pause one clock read with a nested maintenance pass. The dial gates and
 * send fences below establish ordering without scheduling sleeps. */
class ReentrantClock : public fss::IClock {
public:
    uint64_t now{10000};
    mutable std::function<void()> on_read{};
    auto now_ms() const -> uint64_t override
    {
        auto sampled = this->now;
        if (auto callback = std::exchange(this->on_read, {}))
        {
            callback();
        }
        return sampled;
    }
};

/* A connection whose send blocks until it is released, standing in for a peer
 * that completes TLS and then stops reading. shutdownSocket() is the release
 * hook — that is exactly what fss_server::disconnect() calls to unblock a
 * stalled worker before joining it, so overriding it here exercises the real
 * teardown path rather than a test-only escape. */
class BlackHoleConnection : public fss::transport::fss_connection {
    std::mutex block_lock{};
    std::condition_variable block_cv{};
    bool released{false};
public:
    BlackHoleConnection() = default;
    BlackHoleConnection(const BlackHoleConnection &) = delete;
    BlackHoleConnection(BlackHoleConnection &&) = delete;
    auto operator=(const BlackHoleConnection &) -> BlackHoleConnection & = delete;
    auto operator=(BlackHoleConnection &&) -> BlackHoleConnection & = delete;
    ~BlackHoleConnection() override { this->release(); }

    std::atomic<int> sends_entered{0};
    std::atomic<int> sends_completed{0};

    void release()
    {
        {
            std::scoped_lock guard(this->block_lock);
            this->released = true;
        }
        this->block_cv.notify_all();
    }
    void shutdownSocket() override { this->release(); }
protected:
    auto sendMsg(const std::shared_ptr<fss::transport::buf_len> &) -> bool override
    {
        this->sends_entered++;
        {
            std::unique_lock<std::mutex> guard(this->block_lock);
            this->block_cv.wait(guard, [this]() -> bool { return this->released; });
        }
        this->sends_completed++;
        return true;
    }
};

/* Records what the client actually put on the wire. The frames now arrive on
 * the server's outbound worker thread while the test reads them, so unlike the
 * single-threaded CapturingConnection in client.cpp this one publishes them
 * under a lock. */
class RecordingConnection : public fss::transport::fss_connection {
    mutable std::mutex sent_lock{};
    std::condition_variable sent_cv{};
    std::vector<std::shared_ptr<fss::transport::fss_message>> sent{};
public:
    RecordingConnection() = default;
    RecordingConnection(const RecordingConnection &) = delete;
    RecordingConnection(RecordingConnection &&) = delete;
    auto operator=(const RecordingConnection &) -> RecordingConnection & = delete;
    auto operator=(RecordingConnection &&) -> RecordingConnection & = delete;
    ~RecordingConnection() override = default;

    auto waitCount(size_t expected) -> bool
    {
        std::unique_lock<std::mutex> guard(this->sent_lock);
        return this->sent_cv.wait_for(guard, std::chrono::seconds(2),
                                      [&]() -> bool { return this->sent.size() >= expected; });
    }
    auto count() const -> size_t
    {
        std::scoped_lock guard(this->sent_lock);
        return this->sent.size();
    }
    auto at(size_t idx) const -> std::shared_ptr<fss::transport::fss_message>
    {
        std::scoped_lock guard(this->sent_lock);
        return idx < this->sent.size() ? this->sent[idx] : nullptr;
    }
protected:
    auto sendMsg(const std::shared_ptr<fss::transport::buf_len> &bl) -> bool override
    {
        if (auto decoded = fss::transport::fss_message::decode(bl))
        {
            std::scoped_lock guard(this->sent_lock);
            this->sent.push_back(decoded);
            this->sent_cv.notify_all();
        }
        return true;
    }
};

/* fss_server with the protected setConnection exposed so a test can wire it to
 * one of the doubles above without a real socket. */
class InjectableServer : public fss::client_ssl::fss_server {
public:
    using fss_server::fss_server;
    using fss::transport::fss_message_cb::setConnection;
    InjectableServer(const InjectableServer &) = delete;
    InjectableServer(InjectableServer &&) = delete;
    auto operator=(const InjectableServer &) -> InjectableServer & = delete;
    auto operator=(InjectableServer &&) -> InjectableServer & = delete;
    ~InjectableServer() override { this->disconnect(); }
};

/* fss_client with the protected addServer exposed. */
class FanoutClient : public fss::client_ssl::fss_client {
public:
    using fss_client::fss_client;
    FanoutClient(const FanoutClient &) = delete;
    FanoutClient(FanoutClient &&) = delete;
    auto operator=(const FanoutClient &) -> FanoutClient & = delete;
    auto operator=(FanoutClient &&) -> FanoutClient & = delete;
    ~FanoutClient() override = default;
    void add(const std::shared_ptr<fss::client_ssl::fss_server> &server) { this->addServer(server); }
    /* Runs on the maintenance caller, outside the client's list lock. Tests
     * use it to deliver a close while another server is being scheduled. */
    mutable std::function<void()> on_config_read{};
    auto getTcpUserTimeoutMs() const -> unsigned int override
    {
        if (auto callback = std::exchange(this->on_config_read, {}))
        {
            callback();
        }
        return fss_client::getTcpUserTimeoutMs();
    }
    std::atomic<fss::client_ssl::connection_status> last_status{fss::client_ssl::CLIENT_CONNECTION_STATUS_UNKNOWN};
private:
    void connectionStatusChange(fss::client_ssl::connection_status status) override { this->last_status.store(status); }
};

/* A server whose dial blocks until released, standing in for a host that drops
 * SYNs or stalls the TLS handshake — the two cases that cost ~7 s and ~10 s
 * respectively on a real connect. */
class StallingDialServer : public fss::client_ssl::fss_server {
    std::mutex dial_lock{};
    std::condition_variable dial_cv{};
    bool released{false};
public:
    using fss_server::fss_server;
    StallingDialServer(const StallingDialServer &) = delete;
    StallingDialServer(StallingDialServer &&) = delete;
    auto operator=(const StallingDialServer &) -> StallingDialServer & = delete;
    auto operator=(StallingDialServer &&) -> StallingDialServer & = delete;
    ~StallingDialServer() override { this->release(); }

    std::atomic<int> dials_entered{0};

    void release()
    {
        {
            std::scoped_lock guard(this->dial_lock);
            this->released = true;
        }
        this->dial_cv.notify_all();
    }
    /* A real dial is bounded by the connect/handshake timeout, so a disconnect
     * that lands mid-dial completes once that expires. Release here so this
     * double has the same property: without it, disconnect() would join a
     * worker that nothing can ever wake. */
    void disconnect() override
    {
        this->release();
        fss_server::disconnect();
    }
protected:
    auto reconnect_to() -> bool override
    {
        this->dials_entered++;
        std::unique_lock<std::mutex> guard(this->dial_lock);
        this->dial_cv.wait(guard, [this]() -> bool { return this->released; });
        return false;
    }
};

/* A server whose dial succeeds immediately, installing a connection that
 * accepts whatever is written to it. */
class InstantDialServer : public fss::client_ssl::fss_server {
public:
    using fss_server::fss_server;
    InstantDialServer(const InstantDialServer &) = delete;
    InstantDialServer(InstantDialServer &&) = delete;
    auto operator=(const InstantDialServer &) -> InstantDialServer & = delete;
    auto operator=(InstantDialServer &&) -> InstantDialServer & = delete;
    ~InstantDialServer() override { this->disconnect(); }

    std::atomic<int> dials_entered{0};
protected:
    auto reconnect_to() -> bool override
    {
        this->dials_entered++;
        this->setConnection(std::make_shared<RecordingConnection>());
        return true;
    }
};

/* Hold each dial just before identity is sent. The CV establishes the exact
 * ordering of close versus worker completion; timeouts only bound failures. */
class GatedDialServer : public InstantDialServer {
    std::mutex gate_lock{};
    std::condition_variable gate_cv{};
    int entered{0};
    int released{0};
    bool stopping{false};
    bool gate_install{false};
    int installed{0};
    int install_released{0};
public:
    using InstantDialServer::InstantDialServer;
    GatedDialServer(const GatedDialServer &) = delete;
    GatedDialServer(GatedDialServer &&) = delete;
    auto operator=(const GatedDialServer &) -> GatedDialServer & = delete;
    auto operator=(GatedDialServer &&) -> GatedDialServer & = delete;
    ~GatedDialServer() override { this->disconnect(); }

    void gateInstallation()
    {
        std::scoped_lock guard(this->gate_lock);
        this->gate_install = true;
    }
    auto waitInstalled(int attempt) -> bool
    {
        std::unique_lock<std::mutex> guard(this->gate_lock);
        return this->gate_cv.wait_for(guard, std::chrono::seconds(2),
                                      [&]() -> bool { return this->installed >= attempt; });
    }
    void releaseInstallation(int attempt)
    {
        std::scoped_lock guard(this->gate_lock);
        this->install_released = attempt;
        this->gate_cv.notify_all();
    }
    auto waitIdentify(int attempt) -> bool
    {
        std::unique_lock<std::mutex> guard(this->gate_lock);
        return this->gate_cv.wait_for(guard, std::chrono::seconds(2),
                                      [&]() -> bool { return this->entered >= attempt; });
    }
    void releaseIdentify(int attempt)
    {
        std::scoped_lock guard(this->gate_lock);
        this->released = attempt;
        this->gate_cv.notify_all();
    }
    void sendIdentify() override
    {
        {
            std::unique_lock<std::mutex> guard(this->gate_lock);
            this->entered++;
            this->gate_cv.notify_all();
            this->gate_cv.wait(guard, [&]() -> bool { return this->stopping || this->released >= this->entered; });
        }
        fss_server::sendIdentify();
    }
    void disconnect() override
    {
        {
            std::scoped_lock guard(this->gate_lock);
            this->stopping = true;
            this->gate_cv.notify_all();
        }
        fss_server::disconnect();
    }
protected:
    auto reconnect_to() -> bool override
    {
        bool ok = InstantDialServer::reconnect_to();
        std::unique_lock<std::mutex> guard(this->gate_lock);
        ++this->installed;
        this->gate_cv.notify_all();
        this->gate_cv.wait(guard, [&]() -> bool {
            return this->stopping || !this->gate_install || this->install_released >= this->installed;
        });
        return ok;
    }
};

/* Pause the worker as it acquires the previous connection for retirement.
 * A close delivered here still belongs to that previous connection. */
class RetirementGateServer : public GatedDialServer {
    std::mutex retirement_lock{};
    std::condition_variable retirement_cv{};
    bool armed{false};
    bool entered{false};
    bool released{false};
public:
    using GatedDialServer::GatedDialServer;
    using fss::transport::fss_message_cb::setConnection;
    RetirementGateServer(const RetirementGateServer &) = delete;
    RetirementGateServer(RetirementGateServer &&) = delete;
    auto operator=(const RetirementGateServer &) -> RetirementGateServer & = delete;
    auto operator=(RetirementGateServer &&) -> RetirementGateServer & = delete;
    ~RetirementGateServer() override { this->disconnect(); }

    void armRetirement()
    {
        std::scoped_lock guard(this->retirement_lock);
        this->armed = true;
    }
    auto waitRetirement() -> bool
    {
        std::unique_lock<std::mutex> guard(this->retirement_lock);
        return this->retirement_cv.wait_for(guard, std::chrono::seconds(2), [&]() -> bool { return this->entered; });
    }
    void releaseRetirement()
    {
        std::scoped_lock guard(this->retirement_lock);
        this->released = true;
        this->retirement_cv.notify_all();
    }
    auto getConnection() -> std::shared_ptr<fss::transport::fss_connection> override
    {
        auto previous = fss_server::getConnection();
        std::unique_lock<std::mutex> guard(this->retirement_lock);
        if (std::exchange(this->armed, false))
        {
            this->entered = true;
            this->retirement_cv.notify_all();
            this->retirement_cv.wait(guard, [&]() -> bool { return this->released; });
        }
        return previous;
    }
    void disconnect() override
    {
        this->releaseRetirement();
        GatedDialServer::disconnect();
    }
};

auto make_position() -> std::shared_ptr<fss::transport::fss_message_position_report>
{
    return std::make_shared<fss::transport::fss_message_position_report>(-43.5, 172.5, 300U, 0U, 0U, int16_t{0}, 0U,
                                                                         std::string{"T"}, 0U, uint8_t{0}, 0U,
                                                                         uint8_t{0}, uint8_t{0}, uint64_t{0});
}

} // namespace

TEST_CASE("client: sendMsgAll does not stall healthy servers behind a black-holed one (todo/66)")
{
    auto client = std::make_shared<FanoutClient>();

    auto wedged_conn = std::make_shared<BlackHoleConnection>();
    auto wedged = std::make_shared<InjectableServer>(client.get(), "wedged.example", uint16_t{20200}, "", "", "");
    wedged->setConnection(wedged_conn);

    auto healthy_conn = std::make_shared<RecordingConnection>();
    auto healthy = std::make_shared<InjectableServer>(client.get(), "healthy.example", uint16_t{20201}, "", "", "");
    healthy->setConnection(healthy_conn);

    /* Wedged first, so it is ahead of the healthy server in the fan-out order:
     * pre-fix this is precisely the ordering that starved the healthy one. */
    client->add(wedged);
    client->add(healthy);

    auto start = std::chrono::steady_clock::now();
    client->sendMsgAll(make_position());
    auto elapsed = std::chrono::steady_clock::now() - start;

    /* The caller's thread must not have waited on the wedged server's send. */
    REQUIRE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 500);

    /* The healthy server gets its telemetry while the other is still stuck. */
    REQUIRE(fss_test::wait_for([&]() -> bool { return healthy_conn->count() == 1; }));
    REQUIRE(healthy_conn->at(0)->getType() == fss::transport::message_type_position_report);
    REQUIRE(fss_test::wait_for([&]() -> bool { return wedged_conn->sends_entered.load() == 1; }));
    REQUIRE(wedged_conn->sends_completed.load() == 0);

    /* disconnect() shuts the socket down before joining, which is what releases
     * the stalled worker; if that order were wrong this would hang. */
    client->disconnect();
}

TEST_CASE("client: a concurrent fan-out still stamps each connection's own id (todo/12 C8)")
{
    /* sendMsgAll packs once and shares the frame read-only, so no fss_message
     * instance is sent on two connections. Each connection must still stamp its
     * own sequence id into its own copy. Give the two connections different
     * starting counters so a shared id would be unmistakable. */
    auto client = std::make_shared<FanoutClient>();

    auto conn_a = std::make_shared<RecordingConnection>();
    auto server_a = std::make_shared<InjectableServer>(client.get(), "a.example", uint16_t{20202}, "", "", "");
    server_a->setConnection(conn_a);

    auto conn_b = std::make_shared<RecordingConnection>();
    auto server_b = std::make_shared<InjectableServer>(client.get(), "b.example", uint16_t{20203}, "", "", "");
    server_b->setConnection(conn_b);

    /* Advance connection A's id counter to 3 before the fan-out. */
    for (int i = 0; i < 3; i++)
    {
        REQUIRE(conn_a->sendPacked(make_position()->getPacked()));
    }
    REQUIRE(conn_a->count() == 3);

    client->add(server_a);
    client->add(server_b);
    client->sendMsgAll(make_position());

    REQUIRE(fss_test::wait_for([&]() -> bool { return conn_a->count() == 4 && conn_b->count() == 1; }));
    REQUIRE(conn_a->at(3)->getId() == 4); // A's own fourth id
    REQUIRE(conn_b->at(0)->getId() == 1); // B's own first id

    client->disconnect();
}

TEST_CASE("client: a wedged server's outbound queue drops oldest and counts the loss (todo/66)")
{
    auto client = std::make_shared<FanoutClient>();

    auto wedged_conn = std::make_shared<BlackHoleConnection>();
    auto wedged = std::make_shared<InjectableServer>(client.get(), "wedged.example", uint16_t{20204}, "", "", "");
    wedged->setConnection(wedged_conn);
    client->add(wedged);

    /* Park the worker inside the first send, so everything queued after this
     * point stays in the bounded queue and the arithmetic below is exact. */
    client->sendMsgAll(make_position());
    REQUIRE(fss_test::wait_for([&]() -> bool { return wedged_conn->sends_entered.load() == 1; }));
    REQUIRE(wedged->getDroppedSends() == 0);

    constexpr int backlog = 20;
    constexpr uint64_t queue_cap = 8; // fss_server::max_pending_sends
    for (int i = 0; i < backlog; i++)
    {
        client->sendMsgAll(make_position());
    }
    REQUIRE(wedged->getDroppedSends() == backlog - queue_cap);

    client->disconnect();
}

TEST_CASE("client: getServerStats reports one entry per known server (todo/83)")
{
    auto client = std::make_shared<FanoutClient>();
    REQUIRE(client->getServerStats().empty());

    auto configured = std::make_shared<InjectableServer>(client.get(), "conf.example", uint16_t{20210}, "", "", "");
    auto learned = std::make_shared<InjectableServer>(client.get(), "learned.example", uint16_t{20211}, "", "", "");
    learned->setLearned(true);
    learned->setAdmitted(true);
    client->add(configured);
    client->add(learned);

    auto stats = client->getServerStats();
    REQUIRE(stats.size() == 2);
    for (const auto &entry : stats)
    {
        if (entry.address == "conf.example")
        {
            REQUIRE(entry.port == 20210);
            REQUIRE_FALSE(entry.learned);
            REQUIRE_FALSE(entry.admitted);
        }
        else
        {
            REQUIRE(entry.address == "learned.example");
            REQUIRE(entry.port == 20211);
            REQUIRE(entry.learned);
            REQUIRE(entry.admitted);
        }
        REQUIRE(entry.dropped_sends == 0);
    }
}

TEST_CASE("client: getServerStats carries a server's dropped-send count (todo/83)")
{
    auto client = std::make_shared<FanoutClient>();
    auto wedged_conn = std::make_shared<BlackHoleConnection>();
    auto wedged = std::make_shared<InjectableServer>(client.get(), "wedged.example", uint16_t{20212}, "", "", "");
    wedged->setConnection(wedged_conn);
    client->add(wedged);

    client->sendMsgAll(make_position());
    REQUIRE(fss_test::wait_for([&]() -> bool { return wedged_conn->sends_entered.load() == 1; }));
    for (int i = 0; i < 20; i++)
    {
        client->sendMsgAll(make_position());
    }

    auto stats = client->getServerStats();
    REQUIRE(stats.size() == 1);
    REQUIRE(stats.at(0).dropped_sends > 0);
    REQUIRE(stats.at(0).dropped_sends == wedged->getDroppedSends());

    client->disconnect();
}

TEST_CASE("client: an unreachable server does not delay reconnection to a healthy one (todo/66)")
{
    /* attemptReconnect() used to dial each entry in reconnect_servers in turn,
     * on the caller's thread, so a pass cost the SUM of every unreachable
     * server's connect/handshake timeout and a healthy server that dropped in
     * the same window waited behind all of them. */
    auto client = std::make_shared<FanoutClient>();

    auto stalling = std::make_shared<StallingDialServer>(client.get(), "black.example", uint16_t{20205}, "", "", "");
    auto healthy = std::make_shared<InstantDialServer>(client.get(), "good.example", uint16_t{20206}, "", "", "");
    /* Neither is connected, so both land in reconnect_servers — the stalling
     * one first, which is the ordering that starved the healthy one pre-fix. */
    client->add(stalling);
    client->add(healthy);

    auto start = std::chrono::steady_clock::now();
    client->attemptReconnect();
    auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 500);

    /* Both dials are in flight at once: the healthy server connects while the
     * other is still stuck in its connect(). */
    REQUIRE(fss_test::wait_for([&]() -> bool { return healthy->dials_entered.load() == 1; }));
    REQUIRE(fss_test::wait_for([&]() -> bool { return stalling->dials_entered.load() == 1; }));
    REQUIRE(healthy->connected());

    /* The pass after the dial lands harvests it into the live server list. The
     * server list stands in for the admitting server: since todo/79 a
     * connected server is reported as service only once it has admitted the
     * client, so the harvest alone no longer moves the status. Feeding it each
     * pass is harmless — admission is idempotent — and lets the status stay the
     * observable for "harvested AND admitted". */
    REQUIRE(fss_test::wait_for([&]() -> bool {
        client->attemptReconnect();
        healthy->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
        return client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER;
    }));

    /* Being in the live list is what matters: telemetry now reaches it. The
     * connection already carries the version + identity handshake reconnect()
     * sent, so count from there rather than from zero. */
    auto healthy_conn = std::dynamic_pointer_cast<RecordingConnection>(healthy->getConnection());
    REQUIRE(healthy_conn != nullptr);
    const size_t handshake_frames = healthy_conn->count();
    REQUIRE(handshake_frames == 2);
    REQUIRE(healthy_conn->at(0)->getType() == fss::transport::message_type_version);

    client->sendMsgAll(make_position());
    REQUIRE(fss_test::wait_for([&]() -> bool { return healthy_conn->count() == handshake_frames + 1; }));
    REQUIRE(healthy_conn->at(handshake_frames)->getType() == fss::transport::message_type_position_report);

    client->disconnect();
}

TEST_CASE("client: repeated attemptReconnect does not pile up dials on a stalled server (todo/66)")
{
    auto client = std::make_shared<FanoutClient>();
    auto stalling = std::make_shared<StallingDialServer>(client.get(), "black.example", uint16_t{20207}, "", "", "");
    client->add(stalling);

    client->attemptReconnect();
    REQUIRE(fss_test::wait_for([&]() -> bool { return stalling->dials_entered.load() == 1; }));

    /* An application driving reconnection at 1 Hz keeps calling while the dial
     * is stuck. Each call must be a no-op, not another queued attempt. */
    for (int i = 0; i < 20; i++)
    {
        client->attemptReconnect();
    }
    REQUIRE(stalling->dials_entered.load() == 1);

    client->disconnect();
}

TEST_CASE("client: an early close cannot strand a queued reconnect (todo/84)", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<GatedDialServer>(client.get(), "retry.example", uint16_t{20208}, "", "", "");
    auto clock = std::make_shared<fss_test::FakeClock>();
    clock->advance(100000);
    server->setClock(clock);
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(1));
    auto first_conn = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(first_conn != nullptr);
    REQUIRE(first_conn->count() == 1);
    REQUIRE(first_conn->at(0)->getType() == fss::transport::message_type_version);

    /* A connection installed by the dial is not yet eligible for telemetry. */
    client->attemptReconnect();
    client->sendMsgAll(make_position());
    REQUIRE(first_conn->count() == 1);

    bool close_before_publication = false;
    bool close_during_harvest = false;
    bool close_after_promotion = false;
    SECTION("close before the worker publishes success")
    {
        close_before_publication = true;
    }
    SECTION("close after publication but before harvesting") {}
    SECTION("close while maintenance schedules the next server")
    {
        close_during_harvest = true;
    }
    SECTION("close after promotion")
    {
        close_after_promotion = true;
    }

    if (close_before_publication)
    {
        server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
    }
    /* A send queued directly behind reconnect is a completion fence: observing
     * it proves the worker has published its result, without consuming it. */
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(1);
    REQUIRE(first_conn->waitCount(3));
    REQUIRE(first_conn->at(1)->getType() == fss::transport::message_type_identity);
    REQUIRE(first_conn->at(2)->getType() == fss::transport::message_type_position_report);

    if (close_during_harvest)
    {
        auto other = std::make_shared<InstantDialServer>(client.get(), "other.example", uint16_t{20209}, "", "", "");
        client->add(other);
        /* Skip the first server's refresh and close it during the second's.
         * It has already been promoted by then and must return to retry. */
        client->on_config_read = [&]() {
            client->on_config_read = [&]() {
                server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
            };
        };
        client->attemptReconnect();
        REQUIRE_FALSE(static_cast<bool>(client->on_config_read));
    }
    else if (!close_before_publication)
    {
        if (close_after_promotion)
        {
            client->attemptReconnect();
        }
        server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
    }
    REQUIRE_FALSE(server->isServerTimedOut());
    REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_DISCONNECTED);

    /* A retry is required even though no received traffic ever armed liveness.
     * The replacement then earns admission and carries actual fan-out traffic.
     * The first connection never did, so its redial waits out the backoff. */
    clock->advance(2501);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(2));
    auto replacement = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(replacement != nullptr);
    REQUIRE(replacement != first_conn);
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(2);
    REQUIRE(replacement->waitCount(3));
    client->attemptReconnect();
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER);
    client->sendMsgAll(make_position());
    REQUIRE(replacement->waitCount(4));
    REQUIRE(replacement->at(3)->getType() == fss::transport::message_type_position_report);
    REQUIRE(server->dials_entered.load() == 2);
    client->disconnect();
}

TEST_CASE("client: an unharvested reconnect success prevents another queued dial (todo/84)", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<GatedDialServer>(client.get(), "retry.example", uint16_t{20210}, "", "", "");
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(1));
    auto conn = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(conn != nullptr);
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(1);
    REQUIRE(conn->waitCount(3));

    /* Model publication between maintenance's failed harvest and queue call.
     * A second sentinel proves the worker processed everything queued here. */
    server->queueReconnect();
    server->queueSend(make_position()->getPacked());
    REQUIRE(conn->waitCount(4));
    REQUIRE(server->dials_entered.load() == 1);
    client->attemptReconnect();
    client->sendMsgAll(make_position());
    REQUIRE(conn->waitCount(5));
    client->disconnect();
}

TEST_CASE("client: a reentrant maintenance pass cannot redial a promoted success", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<GatedDialServer>(client.get(), "retry.example", uint16_t{20211}, "", "", "");
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(1));
    auto conn = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(conn != nullptr);

    /* The outer pass sees an unfinished attempt. During its config callback,
     * the worker publishes success and a nested pass consumes and promotes it.
     * A pending-success flag alone cannot stop the outer pass's stale retry. */
    bool published = false;
    client->on_config_read = [&]() {
        server->queueSend(make_position()->getPacked());
        server->releaseIdentify(1);
        published = conn->waitCount(3);
        client->attemptReconnect();
    };
    client->attemptReconnect();
    REQUIRE(published);
    REQUIRE_FALSE(static_cast<bool>(client->on_config_read));

    /* This worker fence would stall behind the erroneous second dial. */
    server->queueSend(make_position()->getPacked());
    REQUIRE(conn->waitCount(4));
    REQUIRE(server->dials_entered.load() == 1);
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER);
    client->sendMsgAll(make_position());
    REQUIRE(conn->waitCount(5));
    REQUIRE(server->getConnection() == conn);
    client->disconnect();
}

TEST_CASE("client: an old close during retirement cannot invalidate the replacement", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<RetirementGateServer>(client.get(), "retry.example", uint16_t{20212}, "", "", "");
    auto old_conn = std::make_shared<RecordingConnection>();
    server->setConnection(old_conn);
    old_conn->setHandler(server.get());
    client->add(server);
    /* A timeout has already scheduled the old connection for replacement;
     * its receive thread's close notification has not arrived yet. */
    client->serverRequiresReconnect(server.get());
    server->armRetirement();
    client->attemptReconnect();
    REQUIRE(server->waitRetirement());
    server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
    server->releaseRetirement();

    REQUIRE(server->waitIdentify(1));
    auto replacement = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(replacement != nullptr);
    REQUIRE(replacement != old_conn);
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(1);
    REQUIRE(replacement->waitCount(3));
    client->attemptReconnect();
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER);
    client->sendMsgAll(make_position());
    REQUIRE(replacement->waitCount(4));
    REQUIRE(server->dials_entered.load() == 1);
    client->disconnect();
}

TEST_CASE("client: a stale timeout cannot redial a healthy replacement (todo/90)", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto clock = std::make_shared<ReentrantClock>();
    auto server = std::make_shared<GatedDialServer>(client.get(), "retry.example", uint16_t{20213}, "", "", "");
    server->setClock(clock);
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(1));
    auto old_conn = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(old_conn != nullptr);
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(1);
    REQUIRE(old_conn->waitCount(3));
    client->attemptReconnect();
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    clock->now = 50000;

    std::shared_ptr<RecordingConnection> replacement{};
    bool admit_before_resume = false;
    auto replace = [&]() {
        server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
        client->attemptReconnect();
        REQUIRE(server->waitIdentify(2));
        replacement = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
        REQUIRE(replacement != nullptr);
        REQUIRE(replacement != old_conn);
        server->queueSend(make_position()->getPacked());
        server->releaseIdentify(2);
        REQUIRE(replacement->waitCount(3));
        client->attemptReconnect();
        if (admit_before_resume)
        {
            server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
        }
    };

    SECTION("replacement promoted during the old timeout clock read")
    {
        clock->on_read = replace;
    }
    SECTION("replacement admitted after the timeout decision but before its action")
    {
        /* The next live server's clock pauses the scan after the first
         * server's timeout was already recorded. */
        admit_before_resume = true;
        auto probe_clock = std::make_shared<ReentrantClock>();
        auto probe = std::make_shared<InjectableServer>(client.get(), "probe.example", uint16_t{20214}, "", "", "");
        probe->setClock(probe_clock);
        probe->setConnection(std::make_shared<RecordingConnection>());
        client->add(probe);
        probe->processMessage(std::make_shared<fss::transport::fss_message_identity_required>());
        probe_clock->on_read = replace;
    }
    client->attemptReconnect();
    REQUIRE(replacement != nullptr);
    if (admit_before_resume)
    {
        REQUIRE(server->isAdmitted());
        REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER);
    }
    else
    {
        REQUIRE_FALSE(server->isServerTimedOut());
        server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    }
    /* A direct worker fence catches even a queued extra dial; fan-out then
     * proves that the replacement still belongs to the live list. */
    server->queueSend(make_position()->getPacked());
    REQUIRE(replacement->waitCount(4));
    REQUIRE(server->dials_entered.load() == 2);
    client->sendMsgAll(make_position());
    REQUIRE(replacement->waitCount(5));
    REQUIRE(server->getConnection() == replacement);

    /* A genuine timeout on the current connection must still recover. */
    clock->now = 90000;
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(3));
    REQUIRE_FALSE(server->isAdmitted());
    REQUIRE(server->dials_entered.load() == 3);
    server->releaseIdentify(3);
    client->disconnect();
}

TEST_CASE("client: timeout snapshot cannot pair a new connection with old liveness", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto probe_clock = std::make_shared<ReentrantClock>();
    auto probe = std::make_shared<InjectableServer>(client.get(), "probe.example", uint16_t{20215}, "", "", "");
    probe->setClock(probe_clock);
    probe->setConnection(std::make_shared<RecordingConnection>());
    client->add(probe);
    probe->processMessage(std::make_shared<fss::transport::fss_message_identity_required>());

    auto clock = std::make_shared<ReentrantClock>();
    auto server = std::make_shared<GatedDialServer>(client.get(), "retry.example", uint16_t{20216}, "", "", "");
    server->setClock(clock);
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(1));
    auto old_conn = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(old_conn != nullptr);
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(1);
    REQUIRE(old_conn->waitCount(3));
    client->attemptReconnect();
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    clock->now = 50000;
    server->gateInstallation();

    std::shared_ptr<RecordingConnection> replacement{};
    probe_clock->on_read = [&]() {
        server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
        client->attemptReconnect();
        REQUIRE(server->waitInstalled(2));
        replacement = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
        REQUIRE(replacement != nullptr);
        REQUIRE(replacement != old_conn);
        /* Installation is visible, but the worker has not reset old liveness.
         * The outer pass next examines this server. Finish and promote the
         * replacement only after that pass observes the old armed flag. */
        clock->on_read = [&]() {
            server->releaseInstallation(2);
            REQUIRE(server->waitIdentify(2));
            server->queueSend(make_position()->getPacked());
            server->releaseIdentify(2);
            REQUIRE(replacement->waitCount(3));
            client->attemptReconnect();
        };
    };
    client->attemptReconnect();
    REQUIRE(replacement != nullptr);
    REQUIRE_FALSE(static_cast<bool>(clock->on_read));
    server->queueSend(make_position()->getPacked());
    REQUIRE(replacement->waitCount(4));
    REQUIRE(server->dials_entered.load() == 2);
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER);
    client->sendMsgAll(make_position());
    REQUIRE(replacement->waitCount(5));
    REQUIRE(server->getConnection() == replacement);
    client->disconnect();
}

TEST_CASE("client: fresh traffic cancels a pending timeout on the same connection", "[reconnect-race]")
{
    auto client = std::make_shared<FanoutClient>();
    auto clock = std::make_shared<ReentrantClock>();
    auto server = std::make_shared<GatedDialServer>(client.get(), "retry.example", uint16_t{20217}, "", "", "");
    server->setClock(clock);
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(1));
    auto conn = std::dynamic_pointer_cast<RecordingConnection>(server->getConnection());
    REQUIRE(conn != nullptr);
    server->queueSend(make_position()->getPacked());
    server->releaseIdentify(1);
    REQUIRE(conn->waitCount(3));
    client->attemptReconnect();
    server->processMessage(std::make_shared<fss::transport::fss_message_server_list>());
    clock->now = 50000;

    auto probe_clock = std::make_shared<ReentrantClock>();
    auto probe = std::make_shared<InjectableServer>(client.get(), "probe.example", uint16_t{20218}, "", "", "");
    probe->setClock(probe_clock);
    probe->setConnection(std::make_shared<RecordingConnection>());
    client->add(probe);
    probe->processMessage(std::make_shared<fss::transport::fss_message_identity_required>());

    auto refresh = [&]() { server->processMessage(std::make_shared<fss::transport::fss_message_server_list>()); };
    SECTION("message arrives after detection but before validation")
    {
        probe_clock->on_read = refresh;
    }
    SECTION("message timestamp is newer than the validation clock sample")
    {
        probe_clock->on_read = [&]() {
            clock->on_read = [&]() {
                clock->now = 60000;
                refresh();
            };
        };
    }
    client->attemptReconnect();
    REQUIRE_FALSE(static_cast<bool>(probe_clock->on_read));
    REQUIRE_FALSE(static_cast<bool>(clock->on_read));
    REQUIRE(server->isAdmitted());
    REQUIRE(client->last_status.load() == fss::client_ssl::CLIENT_CONNECTION_STATUS_CONNECTED_1_SERVER);
    server->queueSend(make_position()->getPacked());
    REQUIRE(conn->waitCount(4));
    REQUIRE(server->dials_entered.load() == 1);
    client->sendMsgAll(make_position());
    REQUIRE(conn->waitCount(5));
    REQUIRE(server->getConnection() == conn);

    clock->now += 30001;
    client->attemptReconnect();
    REQUIRE(server->waitIdentify(2));
    REQUIRE_FALSE(server->isAdmitted());
    server->releaseIdentify(2);
    client->disconnect();
}

namespace {

/* Signals when disconnect() reaches the marker connection, i.e. after
 * outbound_stopping is set and before teardown joins the worker. */
class StopSignalConnection : public RecordingConnection {
    std::mutex stop_lock{};
    std::condition_variable stop_cv{};
    bool shut{false};
public:
    StopSignalConnection() = default;
    StopSignalConnection(const StopSignalConnection &) = delete;
    StopSignalConnection(StopSignalConnection &&) = delete;
    auto operator=(const StopSignalConnection &) -> StopSignalConnection & = delete;
    auto operator=(StopSignalConnection &&) -> StopSignalConnection & = delete;
    ~StopSignalConnection() override = default;

    void shutdownSocket() override
    {
        {
            std::scoped_lock guard(this->stop_lock);
            this->shut = true;
        }
        this->stop_cv.notify_all();
        RecordingConnection::shutdownSocket();
    }
    auto waitShutdown() -> bool
    {
        std::unique_lock<std::mutex> guard(this->stop_lock);
        return this->stop_cv.wait_for(guard, std::chrono::seconds(2), [&]() -> bool { return this->shut; });
    }
};

/* Holds the outbound worker at one chosen point until the test releases it
 * explicitly. Unlike GatedDialServer, disconnect() does not open the gate, so
 * the release lands strictly after the stop (todo/89). */
class HeldWorkerServer : public fss::client_ssl::fss_server {
public:
    enum class hold_point { none, dial, handshake, retirement };
private:
    hold_point hold;
    std::thread::id owner{std::this_thread::get_id()};
    std::mutex held_lock{};
    std::condition_variable held_cv{};
    bool reached{false};
    bool released{false};
    int dials{0};
    std::shared_ptr<StopSignalConnection> marker{};

    /* Blocks the worker only; the test thread (the owner) never waits. */
    void holdHere(hold_point where)
    {
        if (where != this->hold || std::this_thread::get_id() == this->owner)
        {
            return;
        }
        std::unique_lock<std::mutex> guard(this->held_lock);
        /* Only the first arrival is the worker; teardown reaches the same
         * calls later from another thread and must not park behind it. */
        if (std::exchange(this->reached, true))
        {
            return;
        }
        this->held_cv.notify_all();
        this->held_cv.wait(guard, [&]() -> bool { return this->released; });
    }
public:
    HeldWorkerServer(hold_point t_hold, fss::client_ssl::fss_client *t_client, std::string t_address, uint16_t t_port)
        : fss_server(t_client, std::move(t_address), t_port, "", "", ""), hold(t_hold)
    {
    }
    HeldWorkerServer(const HeldWorkerServer &) = delete;
    HeldWorkerServer(HeldWorkerServer &&) = delete;
    auto operator=(const HeldWorkerServer &) -> HeldWorkerServer & = delete;
    auto operator=(HeldWorkerServer &&) -> HeldWorkerServer & = delete;
    ~HeldWorkerServer() override
    {
        this->release();
        this->disconnect();
    }

    void adopt(const std::shared_ptr<fss::transport::fss_connection> &t_conn) { this->setConnection(t_conn); }
    auto waitReached() -> bool
    {
        std::unique_lock<std::mutex> guard(this->held_lock);
        return this->held_cv.wait_for(guard, std::chrono::seconds(2), [&]() -> bool { return this->reached; });
    }
    void release()
    {
        std::scoped_lock guard(this->held_lock);
        this->released = true;
        this->held_cv.notify_all();
    }
    auto getMarker() -> std::shared_ptr<StopSignalConnection>
    {
        std::scoped_lock guard(this->held_lock);
        return this->marker;
    }
    auto dialCount() -> int
    {
        std::scoped_lock guard(this->held_lock);
        return this->dials;
    }
    auto getConnection() -> std::shared_ptr<fss::transport::fss_connection> override
    {
        auto current = fss_server::getConnection();
        this->holdHere(hold_point::retirement);
        return current;
    }
    void sendIdentify() override
    {
        this->holdHere(hold_point::handshake);
        fss_server::sendIdentify();
    }
protected:
    auto reconnect_to() -> bool override
    {
        auto dialed = std::make_shared<StopSignalConnection>();
        this->setConnection(dialed);
        {
            std::scoped_lock guard(this->held_lock);
            this->marker = dialed;
            this->dials++;
        }
        this->holdHere(hold_point::dial);
        return true;
    }
};

} // namespace

TEST_CASE("client: stop during a successful queued dial finishes teardown (todo/89)")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<HeldWorkerServer>(HeldWorkerServer::hold_point::dial, client.get(), "stop.example",
                                                     uint16_t{20230});
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitReached());
    auto marker = server->getMarker();
    REQUIRE(marker != nullptr);

    auto teardown = std::async(std::launch::async, [&]() { server->disconnect(); });
    /* Stop is now set and teardown is about to join the worker. */
    REQUIRE(marker->waitShutdown());
    server->release();

    REQUIRE(teardown.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    teardown.get();
    /* Stop stayed terminal: nothing was published and nothing sent after it. */
    REQUIRE_FALSE(server->takeReconnectSucceeded());
    REQUIRE(marker->count() == 0);
    REQUIRE(server->getConnection() == nullptr);
}

TEST_CASE("client: disconnect stops a server that is still being dialled")
{
    /* A subclass calls disconnect() in its destructor to stop the library's
     * threads while its own members still exist. A dial left running would
     * complete, start a receive thread and call handlers on a destroyed
     * object. */
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<HeldWorkerServer>(HeldWorkerServer::hold_point::dial, client.get(), "stop.example",
                                                     uint16_t{20234});
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitReached());
    auto marker = server->getMarker();
    REQUIRE(marker != nullptr);

    auto teardown = std::async(std::launch::async, [&]() { client->disconnect(); });
    const bool stopped = marker->waitShutdown();
    /* Still joining the dial: disconnect() must not return ahead of it. */
    const bool waited = teardown.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout;
    server->release(); /* before any REQUIRE, or a failure would hang teardown */
    REQUIRE(stopped);
    REQUIRE(waited);

    REQUIRE(teardown.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    teardown.get();
    REQUIRE_FALSE(server->takeReconnectSucceeded());
    REQUIRE(marker->count() == 0);
    REQUIRE(server->getConnection() == nullptr);

    /* The stop is terminal: later maintenance does not dial again. */
    client->attemptReconnect();
    REQUIRE(server->dialCount() == 1);
}

TEST_CASE("client: stop during the handshake does not publish success (todo/89)")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<HeldWorkerServer>(HeldWorkerServer::hold_point::handshake, client.get(),
                                                     "stop.example", uint16_t{20231});
    client->add(server);
    client->attemptReconnect();
    REQUIRE(server->waitReached());
    auto marker = server->getMarker();
    REQUIRE(marker != nullptr);

    auto teardown = std::async(std::launch::async, [&]() { server->disconnect(); });
    REQUIRE(marker->waitShutdown());
    server->release();

    REQUIRE(teardown.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    teardown.get();
    REQUIRE_FALSE(server->takeReconnectSucceeded());
    REQUIRE(server->getConnection() == nullptr);
}

TEST_CASE("client: stop while retiring the previous connection never dials (todo/89)")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<HeldWorkerServer>(HeldWorkerServer::hold_point::retirement, client.get(),
                                                     "stop.example", uint16_t{20232});
    auto previous = std::make_shared<StopSignalConnection>();
    server->adopt(previous);
    client->add(server);
    server->processMessage(std::make_shared<fss::transport::fss_message_closed>());
    client->attemptReconnect();
    REQUIRE(server->waitReached());

    auto teardown = std::async(std::launch::async, [&]() { server->disconnect(); });
    REQUIRE(previous->waitShutdown());
    server->release();

    REQUIRE(teardown.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    teardown.get();
    REQUIRE(server->dialCount() == 0);
    REQUIRE_FALSE(server->takeReconnectSucceeded());
    REQUIRE(server->getConnection() == nullptr);
}

TEST_CASE("client: a synchronous reconnect after disconnect restarts the server (todo/89)")
{
    auto client = std::make_shared<FanoutClient>();
    auto server = std::make_shared<HeldWorkerServer>(HeldWorkerServer::hold_point::none, client.get(), "stop.example",
                                                     uint16_t{20233});
    server->release();
    server->queueSend(make_position()->getPacked());
    server->disconnect();

    REQUIRE(server->reconnect());
    server->queueSend(make_position()->getPacked());
    auto marker = server->getMarker();
    REQUIRE(marker != nullptr);
    /* version + identify from the handshake, then the queued frame. */
    REQUIRE(marker->waitCount(3));
}
