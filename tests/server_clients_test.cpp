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
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <sys/socket.h>
#include <unistd.h>

#include "fss-transport.hpp"
#include "fss-server.hpp"
#include "fss.hpp"
#include "db-write-queue.hpp"
#include "mock_database.hpp"
#include "server-clients.hpp"
#include "test_helpers.hpp"

/* Shared controllable clock (tests/test_helpers.hpp). */
using fss_test::FakeClock;

namespace fss = flight_safety_system;

namespace {

class FakeConnection : public fss::transport::fss_connection {
public:
    std::list<std::string> cert_names{};
    bool revoked{false};

    FakeConnection() = default;
    FakeConnection(const FakeConnection &) = delete;
    FakeConnection(FakeConnection &&) = delete;
    auto operator=(const FakeConnection &) -> FakeConnection & = delete;
    auto operator=(FakeConnection &&) -> FakeConnection & = delete;
    ~FakeConnection() override = default;

    auto getClientNames() -> std::list<std::string> override { return cert_names; }
    auto isPeerCertRevoked(const std::string & /*crl_file*/) const -> bool override { return revoked; }

    /* Block (true) or release (false) any in-flight or future sendMsg,
     * modelling a peer whose socket has black-holed (todo/36). Releasing wakes
     * a blocked writer. */
    void setBlocked(bool b)
    {
        {
            std::scoped_lock guard(this->block_lock);
            this->blocked = b;
        }
        this->block_cv.notify_all();
    }
    auto sentSnapshot() -> std::vector<std::shared_ptr<fss::transport::fss_message>>
    {
        std::scoped_lock guard(this->sent_lock);
        return this->sent;
    }
    /* fss_client::disconnect() (todo/52) shuts the connection down and joins
     * its outbound worker BEFORE calling disconnect(), so shutdownSocket() is
     * the hook that must release a blocked send here — it is not fd-mediated,
     * so the base class's fd-shutdown alone would never wake it, and the
     * worker join would hang forever waiting on a send this override never
     * releases. */
    void shutdownSocket() override
    {
        this->shutdown_calls++;
        this->setBlocked(false);
        fss::transport::fss_connection::shutdownSocket();
    }
    void disconnect() override
    {
        this->disconnect_calls++;
        this->setBlocked(false);
        fss::transport::fss_connection::disconnect();
    }
    /* How many times disconnect() has run. fss_client teardown calls it
     * again, so tests assert `> 0` at the moment of interest rather than an
     * exact count. Atomic: disconnect can run on another thread. */
    std::atomic<int> disconnect_calls{0};
    std::atomic<int> shutdown_calls{0};
protected:
    auto sendMsg(const std::shared_ptr<fss::transport::buf_len> &bl) -> bool override
    {
        {
            std::unique_lock<std::mutex> lock(this->block_lock);
            this->block_cv.wait(lock, [this]() -> bool { return !this->blocked; });
        }
        auto msg = fss::transport::fss_message::decode(bl);
        std::scoped_lock guard(this->sent_lock);
        if (msg != nullptr)
        {
            this->sent.push_back(msg);
        }
        return true;
    }
private:
    std::mutex sent_lock{};
    std::mutex block_lock{};
    std::condition_variable block_cv{};
    bool blocked{false};
    std::vector<std::shared_ptr<fss::transport::fss_message>> sent{};
};

/* Models a receive thread that cannot finish until its database read returns.
 * Socket shutdown deliberately does not release this wait. */
class SlowDisconnectConnection : public FakeConnection {
public:
    std::atomic<bool> joining{false};
    void release()
    {
        {
            std::scoped_lock guard(this->mutex);
            this->released = true;
        }
        this->cv.notify_all();
    }
    void disconnect() override
    {
        this->joining = true;
        {
            std::unique_lock guard(this->mutex);
            this->cv.wait(guard, [this]() -> bool { return this->released; });
        }
        FakeConnection::disconnect();
    }
private:
    std::mutex mutex{};
    std::condition_variable cv{};
    bool released{false};
};

/* Count how many messages in `sent` decoded to a T. */
template<typename T>
auto count_sent(const std::vector<std::shared_ptr<fss::transport::fss_message>> &sent) -> std::size_t
{
    std::size_t count = 0;
    for (const auto &m : sent)
    {
        if (std::dynamic_pointer_cast<T>(m))
        {
            ++count;
        }
    }
    return count;
}

auto make_null_writer() -> std::shared_ptr<fss::server::db_write_queue>
{
    return std::make_shared<fss::server::db_write_queue>(
        std::size_t{16}, [](const fss::server::db_write_task &) {}, fss_test::healthy_probe);
}

/* Build a client that has completed the identity handshake as an aircraft. */
auto make_aircraft_client(const std::string &name, fss_test::MockDatabase &mock, server_clients &handler)
    -> std::shared_ptr<fss::server::fss_client>
{
    mock.asset_ids[name] = static_cast<uint64_t>(mock.asset_ids.size() + 1);
    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back(name);
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &handler);
    handler.clientConnected(client);
    client->processMessage(std::make_shared<fss::transport::fss_message_identity>(name));
    return client;
}

} // namespace

TEST_CASE("server_clients: clientConnected increments client count")
{
    server_clients sc;
    fss_test::MockDatabase mock;
    auto conn = std::make_shared<FakeConnection>();
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);
    // No direct count accessor; verify cleanupRemovableClients runs without crash
    sc.cleanupRemovableClients();
}

TEST_CASE("server_clients: cleanup retains a stalled session without blocking fleet work")
{
    fss_test::MockDatabase mock;
    server_clients sc;
    auto conn = std::make_shared<SlowDisconnectConnection>();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, make_null_writer(), &sc);
    sc.clientConnected(client);
    std::weak_ptr<fss::server::fss_client> lifetime = client;
    sc.clientDisconnected(client.get());
    client.reset();

    std::atomic<bool> cleanup_returned{false};
    std::thread main_loop([&]() -> void {
        sc.cleanupRemovableClients();
        cleanup_returned = true;
    });
    bool joining = fss_test::wait_for([&]() -> bool { return conn->joining.load(); });
    bool returned =
        fss_test::wait_for([&]() -> bool { return cleanup_returned.load(); }, std::chrono::milliseconds(500));
    bool retained = !lifetime.expired();
    bool socket_shut_down = conn->shutdown_calls > 0;

    auto healthy_conn = std::make_shared<FakeConnection>();
    auto healthy = std::make_shared<fss::server::fss_client>(healthy_conn, &mock, make_null_writer(), &sc);
    sc.clientConnected(healthy);
    sc.sendRTTRequest();
    bool heartbeat = fss_test::wait_for([&]() -> bool {
        return count_sent<fss::transport::fss_message_rtt_request>(healthy_conn->sentSnapshot()) > 0;
    });
    conn->release();
    main_loop.join();
    bool released = fss_test::wait_for([&]() -> bool { return lifetime.expired(); });
    REQUIRE(joining);
    REQUIRE(returned);
    REQUIRE(retained);
    REQUIRE(socket_shut_down);
    REQUIRE(heartbeat);
    REQUIRE(released);
}

TEST_CASE("server_clients: cleanupRemovableClients decrements total count and is idempotent")
{
    server_clients sc;
    fss_test::MockDatabase mock;

    auto conn1 = std::make_shared<FakeConnection>();
    auto writer1 = make_null_writer();
    auto client1 = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);

    auto conn2 = std::make_shared<FakeConnection>();
    auto writer2 = make_null_writer();
    auto client2 = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);

    sc.clientConnected(client1);
    sc.clientConnected(client2);
    REQUIRE(sc.getTotalClients() == 2);

    sc.clientDisconnected(client1.get());
    REQUIRE(sc.getTotalClients() == 2); // still 2 until cleanup runs

    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1); // one removed

    sc.clientDisconnected(client2.get());
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0); // both removed

    // Second cleanup on empty queue must be a no-op
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);
}

TEST_CASE("server_clients: clientDisconnected moves client to removable queue")
{
    server_clients sc;
    fss_test::MockDatabase mock;
    auto conn = std::make_shared<FakeConnection>();
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);
    sc.clientDisconnected(client.get());
    // After cleanup the disconnected queue should be empty (no crash or assertion)
    sc.cleanupRemovableClients();
    sc.cleanupRemovableClients(); // idempotent
}

TEST_CASE("server_clients: disconnecting unknown client is a no-op")
{
    server_clients sc;
    fss_test::MockDatabase mock;
    auto conn = std::make_shared<FakeConnection>();
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    // Not registered — should not crash
    sc.clientDisconnected(client.get());
    sc.cleanupRemovableClients();
}

TEST_CASE("server_clients: broadcastMsg reaches aircraft clients only")
{
    /* todo/59: the aircraft-only filter in broadcastMsg is by design, not an
     * accident — non-aircraft clients (ADS-B feeders, config utilities) are
     * telemetry producers and never consumers of relayed traffic. Pin that a
     * non-aircraft participant receives nothing from a broadcast, turning the
     * intended behaviour into a tested contract. */
    server_clients sc;
    fss_test::MockDatabase mock;

    // Aircraft client
    auto aircraft = make_aircraft_client("craft1", mock, sc);

    // Non-aircraft client (no identity sent → isAircraft() == false)
    auto conn2 = std::make_shared<FakeConnection>();
    auto writer2 = make_null_writer();
    auto ground = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(ground);

    // Broadcast should not crash and should only target aircraft
    auto msg = std::make_shared<fss::transport::fss_message_rtt_request>();
    sc.broadcastMsg(msg);

    // The non-aircraft client is skipped by broadcastMsg's isAircraft() filter
    // itself (synchronously, before any per-client worker dispatch), so its
    // connection receives nothing regardless of worker-thread timing.
    REQUIRE(conn2->sentSnapshot().empty());
}

TEST_CASE("server_clients: broadcastMsg does not block on one black-holed client (todo/36)")
{
    /* todo/36: broadcastMsg must schedule sends on each client's outbound
     * worker rather than sending inline, or a black-holed peer stalls the
     * caller (the main loop, every 15s, for server-list; a reporting
     * client's own recv thread for position relay) for up to
     * TCP_USER_TIMEOUT. Block one client's socket and assert both that the
     * call itself returns promptly and that the healthy client still
     * receives the broadcast. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["stuck"] = 1;
    mock.asset_ids["healthy"] = 2;

    auto stuck_conn = std::make_shared<FakeConnection>();
    stuck_conn->cert_names.push_back("stuck");
    auto stuck_writer = make_null_writer();
    auto stuck_client = std::make_shared<fss::server::fss_client>(stuck_conn, &mock, stuck_writer, &sc);
    sc.clientConnected(stuck_client);
    stuck_client->processMessage(std::make_shared<fss::transport::fss_message_identity>("stuck"));

    auto healthy_conn = std::make_shared<FakeConnection>();
    healthy_conn->cert_names.push_back("healthy");
    auto healthy_writer = make_null_writer();
    auto healthy_client = std::make_shared<fss::server::fss_client>(healthy_conn, &mock, healthy_writer, &sc);
    sc.clientConnected(healthy_client);
    healthy_client->processMessage(std::make_shared<fss::transport::fss_message_identity>("healthy"));

    /* Both clients already received one server_list send as a side effect of
     * identify (independent of broadcastMsg) — baseline before the broadcast
     * under test, so the assertions below only see what *this* call
     * delivers. */
    std::size_t stuck_before = count_sent<fss::transport::fss_message_server_list>(stuck_conn->sentSnapshot());
    std::size_t healthy_before = count_sent<fss::transport::fss_message_server_list>(healthy_conn->sentSnapshot());

    stuck_conn->setBlocked(true);

    auto server_list = std::make_shared<fss::transport::fss_message_server_list>();
    server_list->addServer("10.0.0.1", 1234);

    auto start = std::chrono::steady_clock::now();
    sc.broadcastMsg(server_list);
    auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE(elapsed < std::chrono::milliseconds(500));

    REQUIRE(fss_test::wait_for([&]() -> bool {
        return count_sent<fss::transport::fss_message_server_list>(healthy_conn->sentSnapshot()) == healthy_before + 1;
    }));
    /* The stuck client's socket is still blocked, so this broadcast has not
     * reached it. */
    REQUIRE(count_sent<fss::transport::fss_message_server_list>(stuck_conn->sentSnapshot()) == stuck_before);

    stuck_conn->setBlocked(false);
    stuck_client->disconnect();
    healthy_client->disconnect();
}

TEST_CASE("server_clients: position relay drops oldest and counts drops once the queue is full (todo/36)")
{
    /* Position relay is a bounded, drop-oldest queue (max_pending_position_relay
     * = 64 in fss-server.hpp, private so hard-coded here) — loss-tolerant
     * telemetry, but the loss must be observable. Push directly via
     * queuePositionRelay() without ever starting the outbound worker (skip
     * activate()/clientConnected()), so nothing drains the queue between
     * pushes and the resulting drop count is deterministic rather than
     * racing worker scheduling. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["stuck"] = 1;

    auto stuck_conn = std::make_shared<FakeConnection>();
    stuck_conn->cert_names.push_back("stuck");
    auto stuck_writer = make_null_writer();
    /* Deliberately not registered via sc.clientConnected(): that would call
     * activate(), starting the outbound worker that drains the very queue
     * this test needs undrained. */
    auto stuck_client = std::make_shared<fss::server::fss_client>(stuck_conn, &mock, stuck_writer, &sc);
    stuck_client->processMessage(std::make_shared<fss::transport::fss_message_identity>("stuck"));

    constexpr uint32_t reports_sent = 70;
    constexpr uint32_t queue_cap = 64;
    for (uint32_t i = 0; i < reports_sent; ++i)
    {
        /* The altitude numbers each report, so the survivors can be told
         * apart below. */
        auto position = std::make_shared<fss::transport::fss_message_position_report>(
            0.0, 0.0, i, 0U, 0U, int16_t{0}, 0U, std::string{}, 0U, uint8_t{0}, 0U, uint8_t{0}, uint8_t{0},
            uint64_t{0});
        /* todo/55: the relay queue now carries the packed frame, shared across
         * recipients, not a decoded message clone. */
        stuck_client->queuePositionRelay(position->getPacked());
    }

    REQUIRE(stuck_client->getPositionRelayDropped() == reports_sent - queue_cap);

    /* The count alone would also pass if the newest report were the one
     * dropped. Start the worker now and check what it drains: the oldest
     * reports are gone, and the newest queue_cap remain, in order. */
    stuck_client->activate();
    auto relayed_altitudes = [&]() -> std::vector<uint32_t> {
        std::vector<uint32_t> altitudes;
        for (const auto &m : stuck_conn->sentSnapshot())
        {
            if (auto r = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(m))
            {
                altitudes.push_back(r->getAltitude());
            }
        }
        return altitudes;
    };
    REQUIRE(fss_test::wait_for([&]() -> bool { return relayed_altitudes().size() >= queue_cap; }));
    std::vector<uint32_t> expected;
    for (uint32_t i = reports_sent - queue_cap; i < reports_sent; ++i)
    {
        expected.push_back(i);
    }
    REQUIRE(relayed_altitudes() == expected);
    stuck_client->disconnect();
}

TEST_CASE("server_clients: broadcast relays coalesce per reported aircraft, not across them (todo/95)")
{
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["rx"] = 1;

    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back("rx");
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);
    client->processMessage(std::make_shared<fss::transport::fss_message_identity>("rx"));

    auto make_report = [](uint32_t icao, uint32_t altitude) {
        return std::make_shared<fss::transport::fss_message_position_report>(0.0, 0.0, altitude, 0U, 0U, int16_t{0},
                                                                             icao, std::string{"X"}, 0U, uint8_t{0}, 0U,
                                                                             uint8_t{0}, uint8_t{0}, uint64_t{0});
    };
    constexpr uint32_t icao_a = 0xAAAAAA;
    constexpr uint32_t icao_b = 0xBBBBBB;
    constexpr uint32_t flood = 100;

    /* A stuck recipient: everything queues behind a parked send. */
    conn->setBlocked(true);
    sc.broadcastMsg(make_report(icao_a, 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    sc.broadcastMsg(make_report(icao_b, 777));
    for (uint32_t i = 2; i <= flood; ++i)
    {
        sc.broadcastMsg(make_report(icao_a, i));
    }
    conn->setBlocked(false);

    REQUIRE(fss_test::wait_for([&]() -> bool {
        for (const auto &m : conn->sentSnapshot())
        {
            auto r = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(m);
            if (r != nullptr && r->getICAOAddress() == icao_a && r->getAltitude() == flood)
            {
                return true;
            }
        }
        return false;
    }));
    std::size_t a_count = 0;
    bool saw_b = false;
    for (const auto &m : conn->sentSnapshot())
    {
        if (auto r = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(m))
        {
            a_count += r->getICAOAddress() == icao_a ? 1U : 0U;
            saw_b = saw_b || r->getICAOAddress() == icao_b;
        }
    }
    /* The one parked in flight, plus the latest: not the flood. */
    REQUIRE(a_count <= 2);
    REQUIRE(saw_b);
    client->disconnect();
}

TEST_CASE("server_clients: own-position relays with no ICAO address coalesce per reporting aircraft (todo/95)")
{
    /* An aircraft reporting its own position has no ICAO address (cap-fmu
     * sends 0), so the relay must be keyed by who reported it: keyed on the
     * address alone, every such report is "no subject", nothing coalesces, and
     * a busy aircraft evicts a quiet one's only position by age again. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["rx"] = 1;

    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back("rx");
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);
    client->processMessage(std::make_shared<fss::transport::fss_message_identity>("rx"));

    auto busy = make_aircraft_client("busy", mock, sc);
    auto quiet = make_aircraft_client("quiet", mock, sc);

    auto make_report = [](const std::string &callsign, uint32_t altitude) {
        return std::make_shared<fss::transport::fss_message_position_report>(0.0, 0.0, altitude, 0U, 0U, int16_t{0}, 0U,
                                                                             callsign, 0U, uint8_t{0}, 0U, uint8_t{0},
                                                                             uint8_t{0}, uint64_t{0});
    };
    /* More than the queue holds (64), so without coalescing the quiet
     * aircraft's report is the oldest queued frame and is evicted. */
    constexpr uint32_t flood = 200;

    /* A stuck recipient: everything queues behind a parked send. */
    conn->setBlocked(true);
    sc.broadcastMsg(make_report("busy", 1), busy.get());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    sc.broadcastMsg(make_report("quiet", 777), quiet.get());
    for (uint32_t i = 2; i <= flood; ++i)
    {
        sc.broadcastMsg(make_report("busy", i), busy.get());
    }
    conn->setBlocked(false);

    REQUIRE(fss_test::wait_for([&]() -> bool {
        for (const auto &m : conn->sentSnapshot())
        {
            auto r = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(m);
            if (r != nullptr && r->getCallSign() == "busy" && r->getAltitude() == flood)
            {
                return true;
            }
        }
        return false;
    }));
    std::size_t busy_count = 0;
    bool saw_quiet = false;
    for (const auto &m : conn->sentSnapshot())
    {
        if (auto r = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(m))
        {
            busy_count += r->getCallSign() == "busy" ? 1U : 0U;
            saw_quiet = saw_quiet || (r->getCallSign() == "quiet" && r->getAltitude() == 777);
        }
    }
    /* The one parked in flight, plus the latest: not the flood. */
    REQUIRE(busy_count <= 2);
    REQUIRE(saw_quiet);
    REQUIRE(client->getPositionRelayDropped() == 0);
    client->disconnect();
    busy->disconnect();
    quiet->disconnect();
}

TEST_CASE("server_clients: broadcastMsg skips the 'except' client")
{
    server_clients sc;
    fss_test::MockDatabase mock;

    auto aircraft = make_aircraft_client("craft1", mock, sc);

    auto msg = std::make_shared<fss::transport::fss_message_rtt_request>();
    // Passing aircraft as the 'except' client — should send to 0 clients (no crash)
    sc.broadcastMsg(msg, aircraft.get());
}

TEST_CASE("server_clients: broadcast stamps a per-connection sequence id into the shared frame (todo/55)")
{
    /* todo/55: broadcastMsg now packs once and shares the frame, read-only,
     * across recipients; sendPacked copies it and stamps this connection's next
     * sequence id straight into the header bytes rather than decoding and
     * re-packing a per-recipient clone. Pin both halves of that: (a) the relayed
     * frame arrives decodable with its payload intact (the bytes were copied),
     * and (b) the id is a per-connection sequence stamped at the offset decode
     * reads it back from — proven by two successive broadcasts landing
     * consecutive ids. A wrong offset would leave the source frame's placeholder
     * id (0) in place, so both would decode as 0 and 0 != 0 + 1. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 1;

    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back("craft1");
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);
    client->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    auto make_report = [](uint32_t altitude) {
        return std::make_shared<fss::transport::fss_message_position_report>(0.0, 0.0, altitude, 0U, 0U, int16_t{0}, 0U,
                                                                             std::string{"TESTID"}, 0U, uint8_t{0}, 0U,
                                                                             uint8_t{0}, uint8_t{0}, uint64_t{0});
    };

    sc.broadcastMsg(make_report(11111U));
    sc.broadcastMsg(make_report(22222U));

    REQUIRE(fss_test::wait_for(
        [&]() -> bool { return count_sent<fss::transport::fss_message_position_report>(conn->sentSnapshot()) == 2; }));

    std::vector<std::shared_ptr<fss::transport::fss_message_position_report>> reports;
    for (const auto &m : conn->sentSnapshot())
    {
        if (auto report = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(m))
        {
            reports.push_back(report);
        }
    }
    REQUIRE(reports.size() == 2);
    // Payload copied verbatim through the byte clone (distinct per broadcast).
    REQUIRE(reports[0]->getAltitude() == 11111U);
    REQUIRE(reports[1]->getAltitude() == 22222U);
    REQUIRE(reports[0]->getCallSign() == "TESTID");
    // Freshly stamped, sequential per-connection id at the header offset.
    REQUIRE(reports[0]->getId() != 0);
    REQUIRE(reports[1]->getId() == reports[0]->getId() + 1);

    client->disconnect();
}

TEST_CASE("server_clients: checkTimeouts disconnects timed-out client")
{
    /* liveness_active is only set after the aircraft identity handshake, so
     * build a fully-identified client via make_aircraft_client. */
    server_clients sc;
    sc.setClientTimeoutMs(1000);

    fss_test::MockDatabase mock;
    auto clock = std::make_shared<FakeClock>();

    mock.asset_ids["craft"] = 1;
    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back("craft");
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    client->setClock(clock);
    client->setTimeoutMs(1000);
    /* Identity handshake sets liveness_active = true. */
    sc.clientConnected(client);
    client->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft"));

    /* Unanswered RTT requests do not disconnect the client; silence does, and
     * checkTimeouts() is the only thing that acts on it. */
    client->sendRTTRequest(std::make_shared<fss::transport::fss_message_rtt_request>());
    clock->advance(1000);
    sc.checkTimeouts();
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);

    clock->advance(1);
    client->sendRTTRequest(std::make_shared<fss::transport::fss_message_rtt_request>());
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);

    sc.checkTimeouts();
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);
}

TEST_CASE("server_clients: checkTimeouts logs warning and disconnects timed-out aircraft client")
{
    /* Verify the FSS_LOG_WARN + clientDisconnected path inside checkTimeouts
     * fires for an identified aircraft client whose clock has advanced past
     * the timeout threshold. */
    server_clients sc;
    sc.setClientTimeoutMs(500);

    fss_test::MockDatabase mock;
    mock.asset_ids["old-craft"] = 1;

    /* Clock starts at 0; identity handshake records last_rtt_response_time=0. */
    auto clock = std::make_shared<FakeClock>();
    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back("old-craft");
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    client->setClock(clock);
    client->setTimeoutMs(500);
    sc.clientConnected(client);
    client->processMessage(std::make_shared<fss::transport::fss_message_identity>("old-craft"));

    /* Advance past the 500 ms threshold so isTimedOut() returns true. */
    clock->advance(1001);
    sc.checkTimeouts();
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);
}

TEST_CASE("server_clients: checkTimeouts leaves non-timed-out clients connected")
{
    server_clients sc;
    sc.setClientTimeoutMs(10000);

    fss_test::MockDatabase mock;
    auto conn = std::make_shared<FakeConnection>();
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);

    auto clock = std::make_shared<FakeClock>();
    client->setClock(clock);
    client->setTimeoutMs(10000);
    sc.clientConnected(client);

    // Time has not advanced — no timeout
    sc.checkTimeouts();
    // No clients moved to disconnected, cleanupRemovableClients is a no-op
    sc.cleanupRemovableClients();
}

TEST_CASE("server_clients: disconnectRevokedClients drops revoked connections")
{
    server_clients sc;
    fss_test::MockDatabase mock;

    auto conn = std::make_shared<FakeConnection>();
    conn->revoked = true;
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);

    sc.disconnectRevokedClients("any.crl");
    sc.cleanupRemovableClients();
}

TEST_CASE("server_clients: destruction races recv-thread disconnect callbacks")
{
    /* Regression: ~server_clients used to join each connection's recv thread
     * while holding the list lock.  A recv thread delivering message_closed
     * calls clientDisconnected(), which needs that same lock — deadlock.
     * Build clients on real socketpair-backed connections (live recv
     * threads), close every peer so the closed messages race the destructor,
     * and require the destructor to complete.  Pre-fix this case hangs. */
    constexpr int n_clients = 8;
    fss_test::MockDatabase mock;
    /* Guard the peer fds so a REQUIRE failure mid-setup cannot leak them
     * into later tests; close_all() doubles as the deliberate trigger for
     * the message_closed deliveries (idempotent with the destructor). */
    struct peer_fd_guard {
        std::vector<int> fds{};
        ~peer_fd_guard() { close_all(); }
        void close_all()
        {
            for (int &fd : fds)
            {
                if (fd >= 0)
                {
                    ::close(fd);
                    fd = -1;
                }
            }
        }
    } peers;
    {
        auto sc = std::make_unique<server_clients>();
        for (int i = 0; i < n_clients; i++)
        {
            int fds[2];
            REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
            peers.fds.push_back(fds[1]);
            auto conn = fss::transport::fss_connection::create(fds[0]);
            auto writer = make_null_writer();
            auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, sc.get());
            sc->clientConnected(client);
        }
        peers.close_all();
        sc.reset();
    }
    SUCCEED("destructor completed without deadlock");
}

TEST_CASE("server_clients: disconnectRevokedClients leaves non-revoked clients")
{
    server_clients sc;
    fss_test::MockDatabase mock;

    auto conn = std::make_shared<FakeConnection>();
    conn->revoked = false;
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);

    sc.disconnectRevokedClients("any.crl");
    // Client should remain connected — cleanupRemovableClients is a no-op
    sc.cleanupRemovableClients();
}

TEST_CASE("server_clients: duplicate identity rejects the newcomer by default (todo/31)")
{
    /* Default policy is duplicate_identity_reject_newcomer. A second
     * connection identifying for an asset_id that already has a live
     * session must be disconnected before ever being marked identified —
     * the first session is untouched. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 42;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);
    first->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));
    REQUIRE(first->getCachedAssetId() == 42);
    REQUIRE(first->isAircraft());

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft1");
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);
    second->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    // The newcomer never identifies.
    REQUIRE(second->getCachedAssetId() == 0);
    REQUIRE_FALSE(second->isAircraft());
    // The first session is unaffected.
    REQUIRE(first->getCachedAssetId() == 42);
    REQUIRE(first->isAircraft());

    // The rejected newcomer was disconnected; only the first remains live.
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: duplicate identity evicts the oldest session when configured (todo/31)")
{
    server_clients sc;
    sc.setDuplicateIdentityPolicy(fss::server::duplicate_identity_evict_oldest);
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 7;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);
    first->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));
    REQUIRE(first->getCachedAssetId() == 7);

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft1");
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);
    second->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    // The newcomer proceeds and identifies normally.
    REQUIRE(second->getCachedAssetId() == 7);
    REQUIRE(second->isAircraft());

    // The existing session was evicted -- only the newcomer remains live.
    REQUIRE(sc.getTotalClients() == 2);
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: duplicate identity check ignores distinct asset ids (todo/31)")
{
    /* Two different aircraft identifying concurrently must never be treated
     * as a conflict, under either policy. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 1;
    mock.asset_ids["craft2"] = 2;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);
    first->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft2");
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);
    second->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft2"));

    REQUIRE(first->getCachedAssetId() == 1);
    REQUIRE(second->getCachedAssetId() == 2);
    REQUIRE(sc.getTotalClients() == 2);
}

TEST_CASE("server_clients: duplicate check is atomic with the claim, not the published id (todo/44)")
{
    /* The todo/44 race distilled: resolveDuplicateIdentity() used to check a
     * snapshot of *published* cached_asset_ids while publication happened
     * later in the caller, so a second identify running between the first's
     * check and its publish saw no conflict and both sessions went live.
     * Model exactly that interleaving: resolve for two clients back-to-back
     * without letting either publish. The claim recorded by the first call
     * must reject the second even though nothing is published yet. */
    server_clients sc;
    fss_test::MockDatabase mock;

    auto conn1 = std::make_shared<FakeConnection>();
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);

    auto conn2 = std::make_shared<FakeConnection>();
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);

    REQUIRE(sc.resolveDuplicateIdentity(first.get(), 42));
    /* Nothing is published yet — exactly the state a concurrent identify
     * that has not reached its cached_asset_id store is in. */
    REQUIRE(first->getCachedAssetId() == 0);
    REQUIRE_FALSE(sc.resolveDuplicateIdentity(second.get(), 42));
}

TEST_CASE("server_clients: eviction keys on the claim, not the published id (todo/44)")
{
    /* Same interleaving as above under duplicate_identity_evict_oldest: the
     * second resolve must find and evict the first claimant even though the
     * first has not yet published its asset id. Pre-todo/44 the snapshot
     * check saw no published match, evicted nobody, and both sessions went
     * live. */
    server_clients sc;
    sc.setDuplicateIdentityPolicy(fss::server::duplicate_identity_evict_oldest);
    fss_test::MockDatabase mock;

    auto conn1 = std::make_shared<FakeConnection>();
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);

    auto conn2 = std::make_shared<FakeConnection>();
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);

    REQUIRE(sc.resolveDuplicateIdentity(first.get(), 7));
    REQUIRE(sc.resolveDuplicateIdentity(second.get(), 7));

    /* The first claimant was evicted; only the second remains live. */
    REQUIRE(sc.getTotalClients() == 2);
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: concurrent identifies for one asset admit exactly one session (todo/44)")
{
    /* todo/44's acceptance criterion driven through the real identify path:
     * release two identification handlers together on separate threads and
     * require that exactly one publishes the shared asset id and becomes an
     * aircraft under reject_newcomer. Repeated so a regression back to
     * check-then-publish gets many chances to interleave badly, and so TSan
     * sees the claim map under real contention. */
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 42;

    constexpr int rounds = 20;
    for (int round = 0; round < rounds; ++round)
    {
        server_clients sc;

        auto conn1 = std::make_shared<FakeConnection>();
        conn1->cert_names.push_back("craft1");
        auto writer1 = make_null_writer();
        auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
        sc.clientConnected(first);

        auto conn2 = std::make_shared<FakeConnection>();
        conn2->cert_names.push_back("craft1");
        auto writer2 = make_null_writer();
        auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
        sc.clientConnected(second);

        std::atomic<bool> go{false};
        auto identify = [&go](const std::shared_ptr<fss::server::fss_client> &client) -> void {
            while (!go.load())
            {
                std::this_thread::yield();
            }
            client->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));
        };
        std::thread t1(identify, first);
        std::thread t2(identify, second);
        go.store(true);
        t1.join();
        t2.join();

        bool first_won = first->getCachedAssetId() == 42 && first->isAircraft();
        bool second_won = second->getCachedAssetId() == 42 && second->isAircraft();
        REQUIRE(first_won != second_won);
        sc.cleanupRemovableClients();
        REQUIRE(sc.getTotalClients() == 1);
    }
}

TEST_CASE("server_clients: concurrent identifies under evict_oldest leave exactly one live session (todo/44)")
{
    /* Under evict_oldest both concurrent identifies return true (the later
     * claimant dethrones the earlier one), so the invariant is at the session
     * level: exactly one live session may remain, whichever thread won. */
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 7;

    server_clients sc;
    sc.setDuplicateIdentityPolicy(fss::server::duplicate_identity_evict_oldest);

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft1");
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);

    std::atomic<bool> go{false};
    auto identify = [&go](const std::shared_ptr<fss::server::fss_client> &client) -> void {
        while (!go.load())
        {
            std::this_thread::yield();
        }
        client->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));
    };
    std::thread t1(identify, first);
    std::thread t2(identify, second);
    go.store(true);
    t1.join();
    t2.join();

    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);

    /* The claim followed the survivor: a third session identifying the same
     * asset must find exactly one owner to evict and become the sole live
     * session itself. */
    auto conn3 = std::make_shared<FakeConnection>();
    conn3->cert_names.push_back("craft1");
    auto writer3 = make_null_writer();
    auto third = std::make_shared<fss::server::fss_client>(conn3, &mock, writer3, &sc);
    sc.clientConnected(third);
    third->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    REQUIRE(third->getCachedAssetId() == 7);
    REQUIRE(third->isAircraft());
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: a message processed after teardown is a no-op, not a crash")
{
    /* Distilled from a TSan CI crash (PR #332): under evict_oldest, the
     * evictor's disconnect() clears the victim's connection while the
     * victim's identify is still in flight, and the identify tail called
     * getConnection()->sendMsg() with no null guard. In production the
     * recv-thread join inside disconnect() serialises the two, but the
     * contract is subtle enough to pin: processMessage on a torn-down
     * client must complete harmlessly. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 1;

    auto conn = std::make_shared<FakeConnection>();
    conn->cert_names.push_back("craft1");
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);

    client->disconnect(); // clears the connection out from under later calls

    client->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));
    REQUIRE(!client->isAircraft());
    REQUIRE(client->getCachedAssetId() == 0);
}

TEST_CASE("server_clients: distinct asset ids still identify concurrently (todo/44)")
{
    /* Closing the duplicate race must not serialise or reject unrelated
     * identifies: two different aircraft released together must both go
     * live. */
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 1;
    mock.asset_ids["craft2"] = 2;

    server_clients sc;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft2");
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);

    std::atomic<bool> go{false};
    auto identify = [&go](const std::shared_ptr<fss::server::fss_client> &client, const std::string &name) -> void {
        while (!go.load())
        {
            std::this_thread::yield();
        }
        client->processMessage(std::make_shared<fss::transport::fss_message_identity>(name));
    };
    std::thread t1(identify, first, "craft1");
    std::thread t2(identify, second, "craft2");
    go.store(true);
    t1.join();
    t2.join();

    REQUIRE(first->getCachedAssetId() == 1);
    REQUIRE(first->isAircraft());
    REQUIRE(second->getCachedAssetId() == 2);
    REQUIRE(second->isAircraft());
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 2);
}

TEST_CASE("server_clients: a disconnected session's asset id can be claimed again (todo/44)")
{
    /* The claim must be released when its owner disconnects, or under
     * reject_newcomer every reconnect after a timeout/network drop would be
     * refused until server restart. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 42;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);
    first->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));
    REQUIRE(first->getCachedAssetId() == 42);

    sc.clientDisconnected(first.get());
    sc.cleanupRemovableClients();

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft1");
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);
    second->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    REQUIRE(second->getCachedAssetId() == 42);
    REQUIRE(second->isAircraft());
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: a claim that never published is still released on disconnect (todo/44)")
{
    /* Releases scan by owner, not by the client's published id: a client that
     * claimed an asset id but disconnected before its identify stored
     * cached_asset_id (timed out or evicted mid-identify) must not leave the
     * id unclaimable until restart. */
    server_clients sc;
    fss_test::MockDatabase mock;

    auto conn1 = std::make_shared<FakeConnection>();
    auto writer1 = make_null_writer();
    auto first = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(first);

    auto conn2 = std::make_shared<FakeConnection>();
    auto writer2 = make_null_writer();
    auto second = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(second);

    REQUIRE(sc.resolveDuplicateIdentity(first.get(), 42));
    REQUIRE(first->getCachedAssetId() == 0); // claimed, never published
    sc.clientDisconnected(first.get());
    sc.cleanupRemovableClients();

    REQUIRE(sc.resolveDuplicateIdentity(second.get(), 42));
}

TEST_CASE("server_clients: a removed session cannot reclaim an identity")
{
    server_clients sc;
    SECTION("reject newcomer") {}
    SECTION("evict oldest")
    {
        sc.setDuplicateIdentityPolicy(fss::server::duplicate_identity_evict_oldest);
    }
    fss_test::MockDatabase mock;
    auto stale =
        std::make_shared<fss::server::fss_client>(std::make_shared<FakeConnection>(), &mock, make_null_writer(), &sc);
    // A never-admitted session cannot create a claim either.
    REQUIRE_FALSE(sc.resolveDuplicateIdentity(stale.get(), 42));
    sc.clientConnected(stale);
    REQUIRE(sc.resolveDuplicateIdentity(stale.get(), 42));
    sc.clientDisconnected(stale.get());
    // Model a registry read returning after removal, before cleanup completes.
    REQUIRE_FALSE(sc.resolveDuplicateIdentity(stale.get(), 42));
    auto newcomer =
        std::make_shared<fss::server::fss_client>(std::make_shared<FakeConnection>(), &mock, make_null_writer(), &sc);
    sc.clientConnected(newcomer);
    REQUIRE(sc.resolveDuplicateIdentity(newcomer.get(), 42));
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: disconnectAll severs every live session (todo/34)")
{
    /* Unconditional counterpart of disconnectRevokedClients, used by the
     * main loop's sustained-DB-write-failure guard: every connected client
     * must be severed, revoked or not. */
    server_clients sc;
    fss_test::MockDatabase mock;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->revoked = false;
    auto writer1 = make_null_writer();
    auto client1 = std::make_shared<fss::server::fss_client>(conn1, &mock, writer1, &sc);
    sc.clientConnected(client1);

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->revoked = false;
    auto writer2 = make_null_writer();
    auto client2 = std::make_shared<fss::server::fss_client>(conn2, &mock, writer2, &sc);
    sc.clientConnected(client2);

    REQUIRE(sc.getTotalClients() == 2);
    auto severed = sc.disconnectAll();
    REQUIRE(severed == 2);

    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);
}

TEST_CASE("server_clients: degraded gate refuses new sessions (todo/47)")
{
    server_clients sc;
    fss_test::MockDatabase mock;
    fss_test::scoped_log_level log_guard("error");

    sc.setDegraded(true);

    auto conn = std::make_shared<FakeConnection>();
    auto writer = make_null_writer();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
    sc.clientConnected(client);

    /* Never admitted: no session slot, and the connection was severed. */
    REQUIRE(sc.getTotalClients() == 0);
    REQUIRE(conn->disconnect_calls > 0);
}

TEST_CASE("server_clients: clearing the degraded gate readmits sessions (todo/47)")
{
    server_clients sc;
    fss_test::MockDatabase mock;
    fss_test::scoped_log_level log_guard("error");

    sc.setDegraded(true);
    {
        auto conn = std::make_shared<FakeConnection>();
        auto writer = make_null_writer();
        auto refused = std::make_shared<fss::server::fss_client>(conn, &mock, writer, &sc);
        sc.clientConnected(refused);
        REQUIRE(sc.getTotalClients() == 0);
    }

    sc.setDegraded(false);
    /* A full identify must succeed post-recovery, not just raw admission. */
    auto client = make_aircraft_client("craft-recovered", mock, sc);
    REQUIRE(sc.getTotalClients() == 1);
    REQUIRE(client->isAircraft());
}

TEST_CASE("server_clients: gate-then-sever leaves no session live or admissible (todo/45+47)")
{
    /* The main loop's trip sequence: setDegraded(true) *then* disconnectAll().
     * Afterwards no pre-trip session survives and no new session can enter,
     * which is the property that turns the fail-safe from a reconnect flap
     * into one latched comms-loss event. */
    server_clients sc;
    fss_test::MockDatabase mock;
    fss_test::scoped_log_level log_guard("error");

    auto craft1 = make_aircraft_client("craft1", mock, sc);
    auto craft2 = make_aircraft_client("craft2", mock, sc);
    REQUIRE(sc.getTotalClients() == 2);

    sc.setDegraded(true);
    REQUIRE(sc.disconnectAll() == 2);
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);

    /* The severed aircraft's immediate reconnect attempt is refused. */
    auto reconnect_conn = std::make_shared<FakeConnection>();
    reconnect_conn->cert_names.push_back("craft1");
    auto reconnect_writer = make_null_writer();
    auto reconnecting = std::make_shared<fss::server::fss_client>(reconnect_conn, &mock, reconnect_writer, &sc);
    sc.clientConnected(reconnecting);
    REQUIRE(sc.getTotalClients() == 0);
    REQUIRE(reconnect_conn->disconnect_calls > 0);

    /* Recovery lifts the gate and the same asset can come back. */
    sc.setDegraded(false);
    auto returned = make_aircraft_client("craft1", mock, sc);
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: pollCommands fans the batched read out to the owning clients")
{
    /* The batched pollCommands (todo/23) must deliver each asset's newest
     * command to exactly the client that owns that asset, and stage nothing for
     * a client whose asset has no pending command -- the same per-client outcome
     * the old one-getCommand-per-client loop produced. Built inline rather than
     * via make_aircraft_client so the test keeps each FakeConnection to inspect
     * what was sent. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 1;
    mock.asset_ids["craft2"] = 2;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto client1 = std::make_shared<fss::server::fss_client>(conn1, &mock, make_null_writer(), &sc);
    /* Identify before pushing the command so the identify-time dispatch path
     * does not deliver it -- this isolates pollCommands as the sole delivery. */
    sc.clientConnected(client1);
    client1->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft2");
    auto client2 = std::make_shared<fss::server::fss_client>(conn2, &mock, make_null_writer(), &sc);
    sc.clientConnected(client2);
    client2->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft2"));

    /* Only craft1 (asset 1) has a pending command. */
    mock.pushCommand(
        1, std::make_shared<fss::server::asset_command>(uint64_t{100}, uint64_t{1000}, "RTL", 0.0, 0.0, uint32_t{0}));

    sc.pollCommands(&mock);

    /* sendCommand() is synchronous; it dispatches whatever pollCommands staged. */
    client1->sendCommand();
    client2->sendCommand();

    REQUIRE(count_sent<fss::transport::fss_message_asset_command>(conn1->sentSnapshot()) == 1);
    REQUIRE(count_sent<fss::transport::fss_message_asset_command>(conn2->sentSnapshot()) == 0);
}

TEST_CASE("server_clients: a failed batched read leaves pending commands intact (todo/69)")
{
    /* A read that fails reports nullopt, and every asset is then absent from
     * nothing rather than absent from a partial map. pollCommands must leave
     * each client's staged command alone and wait for the next tick, instead of
     * clearing the fleet's pending commands on the strength of a failed read. */
    server_clients sc;
    fss_test::MockDatabase mock;
    mock.asset_ids["craft1"] = 1;

    auto conn1 = std::make_shared<FakeConnection>();
    conn1->cert_names.push_back("craft1");
    auto client1 = std::make_shared<fss::server::fss_client>(conn1, &mock, make_null_writer(), &sc);
    sc.clientConnected(client1);
    client1->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    mock.pushCommand(
        1, std::make_shared<fss::server::asset_command>(uint64_t{100}, uint64_t{1000}, "RTL", 0.0, 0.0, uint32_t{0}));

    /* A good poll stages the command. */
    sc.pollCommands(&mock);

    /* The read now fails. Before todo/69 this cleared the staged command,
     * because an asset missing from a partial map was read as "no command". */
    mock.command_read_fail = true;
    sc.pollCommands(&mock);

    client1->sendCommand();
    REQUIRE(count_sent<fss::transport::fss_message_asset_command>(conn1->sentSnapshot()) == 1);

    /* A recovered read that finds the command gone does clear it: an engaged
     * map with the asset absent is the genuinely-no-command answer, and
     * sendCommand() then has nothing staged to send. */
    mock.command_read_fail = false;
    mock.commands.clear();
    sc.pollCommands(&mock);
    const std::size_t sent_before = count_sent<fss::transport::fss_message_asset_command>(conn1->sentSnapshot());
    client1->sendCommand();
    REQUIRE(count_sent<fss::transport::fss_message_asset_command>(conn1->sentSnapshot()) == sent_before);
}

TEST_CASE("server_clients: retiring a live asset severs its session (todo/80)")
{
    /* The gap todo/80 closes. Filtering the identify query alone is not enough:
     * a session caches its asset_id at identification and never repeats that
     * lookup, so an aircraft that was active when it connected keeps flying,
     * writing telemetry and receiving commands for as long as it stays
     * connected. Enforcement has to reach the live session too. */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto client = make_aircraft_client("craft1", mock, sc);
    const uint64_t asset_id = client->getCachedAssetId();
    REQUIRE(asset_id != 0);
    REQUIRE(sc.getTotalClients() == 1);

    /* Held from here: fss_client releases its connection during teardown, so
     * getConnection() is null by the time the severance has happened and the
     * shutdown_calls counter has to be reached through a pointer taken while
     * the session is still live. */
    auto conn = std::dynamic_pointer_cast<FakeConnection>(client->getConnection());
    REQUIRE(conn != nullptr);

    /* While active, the poll finds nothing and severs nobody. */
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 0);
    REQUIRE(sc.getTotalClients() == 1);
    REQUIRE(conn->shutdown_calls == 0);

    mock.setAssetRetired(asset_id, true);
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 1);
    REQUIRE(conn->shutdown_calls > 0);
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);
}

TEST_CASE("server_clients: detection and severing are split across the two threads (todo/80)")
{
    /* pollRetiredAssets() runs on the command poller (it is a DB read);
     * disconnect() blocks on socket I/O and joins the recv thread, so the
     * severing is the main loop's. The poll must therefore stage the work and
     * sever nobody itself -- if it ever disconnects inline, one black-holed
     * peer stalls command polling for the whole fleet. */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto client = make_aircraft_client("craft1", mock, sc);
    mock.setAssetRetired(client->getCachedAssetId(), true);
    /* Held across the severance -- see the note in the test above. */
    auto conn = std::dynamic_pointer_cast<FakeConnection>(client->getConnection());
    REQUIRE(conn != nullptr);

    sc.pollRetiredAssets(&mock);
    REQUIRE(conn->shutdown_calls == 0); /* staged, not severed */
    REQUIRE(sc.getTotalClients() == 1);

    REQUIRE(sc.disconnectRetiredClients() == 1);
    REQUIRE(conn->shutdown_calls > 0);
}

TEST_CASE("server_clients: repeated polls before a drain sever the session once (todo/80)")
{
    /* The poller observes the same retirement every second until the main loop
     * drains. Severing is idempotent, so a duplicated hand-off would still be
     * correct -- but it would log a second severance warning for a session that
     * only ever existed once, which is exactly the sort of thing an operator
     * reads as a second aircraft. */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto client = make_aircraft_client("craft1", mock, sc);
    mock.setAssetRetired(client->getCachedAssetId(), true);

    sc.pollRetiredAssets(&mock);
    sc.pollRetiredAssets(&mock);
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 1);
    /* And the drain leaves nothing behind for the next tick. */
    REQUIRE(sc.disconnectRetiredClients() == 0);
}

TEST_CASE("server_clients: a failed retirement read severs nobody (todo/80)")
{
    /* nullopt is not an empty set. An empty set means "every one of these is
     * active"; a failed read means nothing is known. Both leave the fleet
     * connected here, but only one of them is allowed to -- the distinction
     * exists so that a *successful* read finding retirements still severs
     * while a read outage never does. Asserting the read was attempted keeps
     * this from passing for the wrong reason (a poll that never ran). */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto client = make_aircraft_client("craft1", mock, sc);
    mock.setAssetRetired(client->getCachedAssetId(), true);

    mock.retired_read_fail = true;
    const int reads_before = mock.retired_reads.load();
    sc.pollRetiredAssets(&mock);
    REQUIRE(mock.retired_reads.load() > reads_before);
    REQUIRE(sc.disconnectRetiredClients() == 0);
    REQUIRE(sc.getTotalClients() == 1);

    /* And once the read recovers, the retirement it could not see is enforced
     * on the next pass rather than being lost. */
    mock.retired_read_fail = false;
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 1);
}

TEST_CASE("server_clients: retirement severs only the retired asset's session (todo/80)")
{
    /* The batched read answers for the whole identified fleet at once, so the
     * failure that matters is a retirement severing its neighbours. */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto doomed = make_aircraft_client("craft1", mock, sc);
    auto bystander = make_aircraft_client("craft2", mock, sc);
    REQUIRE(doomed->getCachedAssetId() != bystander->getCachedAssetId());

    mock.setAssetRetired(doomed->getCachedAssetId(), true);
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 1);

    auto *bystander_conn = dynamic_cast<FakeConnection *>(bystander->getConnection().get());
    REQUIRE(bystander_conn != nullptr);
    REQUIRE(bystander_conn->shutdown_calls == 0);
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: an unidentified client is never severed as retired (todo/80)")
{
    /* A client that has not identified has no asset_id, so it cannot be
     * retired -- and must not be swept up by a poll that keys on 0 by
     * accident. The identify timeout is what removes these, not this path. */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto conn = std::make_shared<FakeConnection>();
    auto client = std::make_shared<fss::server::fss_client>(conn, &mock, make_null_writer(), &sc);
    sc.clientConnected(client);
    REQUIRE(client->getCachedAssetId() == 0);

    /* Retire the id an unidentified client would report if 0 were ever
     * treated as a real asset id. */
    mock.setAssetRetired(0, true);
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 0);
    REQUIRE(conn->shutdown_calls == 0);
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: reactivation lets the same asset identify again (todo/80)")
{
    /* Retirement is reversible, and the reversal has to work without a server
     * restart. The trap is asset_owners: the severed session's claim on the
     * asset_id is released by clientDisconnected(), and if any severing path
     * skipped that, the id would stay unclaimable and the reactivated aircraft
     * would be rejected as a duplicate of a session that no longer exists. */
    server_clients sc;
    fss_test::MockDatabase mock;
    auto client = make_aircraft_client("craft1", mock, sc);
    const uint64_t asset_id = client->getCachedAssetId();

    mock.setAssetRetired(asset_id, true);
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 1);
    sc.cleanupRemovableClients();
    REQUIRE(sc.getTotalClients() == 0);

    /* Reactivated in fss-web: a fresh connection identifies under the original
     * id, with the history that was never deleted still hanging off it. */
    mock.setAssetRetired(asset_id, false);
    auto conn2 = std::make_shared<FakeConnection>();
    conn2->cert_names.push_back("craft1");
    auto returned = std::make_shared<fss::server::fss_client>(conn2, &mock, make_null_writer(), &sc);
    sc.clientConnected(returned);
    returned->processMessage(std::make_shared<fss::transport::fss_message_identity>("craft1"));

    REQUIRE(returned->getCachedAssetId() == asset_id);
    REQUIRE(returned->isAircraft());
    REQUIRE(sc.getTotalClients() == 1);

    /* And it stays connected through a poll, rather than being severed by a
     * stale observation of the retirement it has just come back from. */
    sc.pollRetiredAssets(&mock);
    REQUIRE(sc.disconnectRetiredClients() == 0);
    REQUIRE(sc.getTotalClients() == 1);
}

TEST_CASE("server_clients: concurrent duplicate claims emit one audit event (todo/77)")
{
    server_clients sc;
    bool evict = false;
    SECTION("reject newcomer") {}
    SECTION("evict incumbent")
    {
        evict = true;
        sc.setDuplicateIdentityPolicy(fss::server::duplicate_identity_evict_oldest);
    }
    fss_test::MockDatabase mock;
    std::vector<fss::server::identity_event_write> events;
    auto writer = std::make_shared<fss::server::db_write_queue>(
        10,
        [&](const fss::server::db_write_task &task) -> void {
            if (const auto *event = std::get_if<fss::server::identity_event_write>(&task))
            {
                events.push_back(*event);
            }
        },
        fss_test::healthy_probe);
    auto first = std::make_shared<fss::server::fss_client>(std::make_shared<FakeConnection>(), &mock, writer, &sc);
    auto second = std::make_shared<fss::server::fss_client>(std::make_shared<FakeConnection>(), &mock, writer, &sc);
    sc.clientConnected(first);
    sc.clientConnected(second);
    std::atomic<bool> go{false};
    bool first_won = false;
    bool second_won = false;
    auto claim = [&](fss::server::fss_client *client, bool &result) -> void {
        while (!go.load())
        {
            std::this_thread::yield();
        }
        result = sc.resolveDuplicateIdentity(client, 77);
    };
    std::thread one(claim, first.get(), std::ref(first_won));
    std::thread two(claim, second.get(), std::ref(second_won));
    go.store(true);
    one.join();
    two.join();
    // A timed-out/unregistered caller returning false is not another duplicate.
    auto removed = std::make_shared<fss::server::fss_client>(std::make_shared<FakeConnection>(), &mock, writer, &sc);
    REQUIRE_FALSE(sc.resolveDuplicateIdentity(removed.get(), 77));
    writer->stop(); // join the only thread accessing events before inspection
    REQUIRE(events.size() == 1);
    const auto &event = events.front();
    REQUIRE(event.asset_id == 77);
    REQUIRE(event.event_id.size() == 36);
    REQUIRE(event.timestamp_ms > 0);
    REQUIRE(event.outcome == (evict ? "incumbent_evicted" : "newcomer_rejected"));
    REQUIRE(event.incumbent != event.newcomer);
    REQUIRE(event.incumbent.find("session_id") != std::string::npos);
    REQUIRE(event.newcomer.find("session_id") != std::string::npos);
    REQUIRE((first_won && second_won) == evict);
    REQUIRE((first_won || second_won));
}
