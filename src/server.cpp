#include "fss-transport.hpp"
#include "fss-transport-ssl.hpp"
#include "fss-log.hpp"
#include "fss.hpp"
#include "fss-server.hpp"
#include "server-clients.hpp"
#include "server-failsafe.hpp"
#include "json-config.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <fstream>
#include <csignal>
#include <list>
#include <memory>
#include <mutex>
#include <atomic>
#include <string>
#include <thread>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Weffc++"
#include <json/json.h>
#pragma GCC diagnostic pop

#include <unistd.h>

namespace flight_safety_system::server {
/* Defined in client_session.cpp. Exposed here so the periodic broadcast
 * of the active server list can reuse the helper. */
auto build_server_list_msg(IDatabase *dbc) -> std::shared_ptr<transport::fss_message_server_list>;
} // namespace flight_safety_system::server

volatile sig_atomic_t running = 1;
volatile sig_atomic_t reload_crl = 0;

void sigIntHandler(int signum __attribute__((unused)))
{
    running = 0;
}

void sigHupHandler(int signum __attribute__((unused)))
{
    reload_crl = 1;
}

auto main(int argc, char *argv[]) -> int
{
    struct sigaction sa_int = {};
    sa_int.sa_handler = sigIntHandler;
    sigemptyset(&sa_int.sa_mask);
    sa_int.sa_flags = 0;
    sigaction(SIGINT, &sa_int, nullptr);
    struct sigaction sa_term = {};
    sa_term.sa_handler = sigIntHandler;
    sigemptyset(&sa_term.sa_mask);
    sa_term.sa_flags = 0;
    sigaction(SIGTERM, &sa_term, nullptr);
    struct sigaction sa_hup = {};
    sa_hup.sa_handler = sigHupHandler;
    sigemptyset(&sa_hup.sa_mask);
    sa_hup.sa_flags = 0;
    sigaction(SIGHUP, &sa_hup, nullptr);
    struct sigaction sa_pipe = {};
    sa_pipe.sa_handler = SIG_IGN;
    sigemptyset(&sa_pipe.sa_mask);
    sa_pipe.sa_flags = 0;
    sigaction(SIGPIPE, &sa_pipe, nullptr);
    std::string conf_file = (argc > 1 ? std::string(argv[1]) : "/etc/fss/server.json");
    std::ifstream configfile(conf_file);
    if (!configfile.is_open())
    {
        FSS_LOG_ERROR("server", "Failed to load configuration: " << conf_file);
        return 1;
    }
    /* Read the whole configuration inside one try block: jsoncpp throws
     * Json::Exception on malformed JSON and on wrong-typed values (e.g.
     * "port": "8080"), and an uncaught throw here would std::terminate
     * without saying which field is bad. All values land in locals so no
     * config access happens after this block. */
    constexpr int default_pg_port = 5432;
    constexpr std::size_t default_db_queue_depth = 10000;
    constexpr int default_client_timeout_sec = 30;
    constexpr int default_identify_timeout_sec = 30;
    constexpr uint64_t default_position_staleness_ms = flight_safety_system::server::default_position_staleness_ms;
    constexpr uint64_t default_rate_capacity = 100;
    constexpr uint64_t default_rate_refill_per_s = 20;
    constexpr uint64_t default_feeder_rate_capacity = 1000;
    constexpr uint64_t default_feeder_rate_refill_per_s = 200;
    constexpr auto default_duplicate_identity_policy = flight_safety_system::server::duplicate_identity_reject_newcomer;
    /* todo/34: default 5s age for a sustained DB-write-failure incident
     * (see server-failsafe.hpp) before the fail-safe trips: every connected
     * client is severed and new sessions are refused (todo/45+47). A single
     * transient failure never trips this -- the trip requires a new failure
     * arriving once the incident spans the threshold, so only sustained
     * failure -- what disk-full looks like -- can fire it. Command
     * dispatch/ack drops trip unconditionally, with no threshold (todo/45). */
    constexpr uint64_t default_db_write_failure_disconnect_secs = 5;
    /* Two roles (same meaning: how long with no new failure before the
     * incident is considered over). Outside a trip: how long failures may
     * pause and still chain into one incident (PR #327 review: configurable
     * for deployments whose telemetry cadence differs from the 5s default).
     * While degraded: the quiet window that, once the write queue has also
     * drained, ends the degraded state and readmits sessions (todo/47). */
    constexpr uint64_t default_db_write_failure_recovery_grace_secs = 15;
    /* todo/81: how many times the recovery grace above may be multiplied for a
     * database that keeps failing (see server-failsafe.hpp). At the two defaults
     * a first trip holds the gate for 15s and an eighth trip within the hour
     * holds it for two minutes. 1 disables the back-off. */
    constexpr uint64_t default_db_write_failure_recovery_backoff_max = 8;
    constexpr unsigned int default_tls_handshake_timeout_ms =
        flight_safety_system::transport_ssl::default_handshake_timeout_ms;
    constexpr std::size_t default_max_concurrent_handshakes = 64;
    int listen_port = 0;
    int pg_port = default_pg_port;
    std::string pg_host;
    std::string pg_user;
    /* todo/43: held wiped (secure_string) rather than resident as a plain
     * std::string for the process's whole lifetime. */
    flight_safety_system::secure_string pg_pass;
    std::string pg_db;
    std::size_t db_queue_depth = default_db_queue_depth;
    uint64_t client_timeout_sec = default_client_timeout_sec;
    uint64_t identify_timeout_sec = default_identify_timeout_sec;
    uint64_t position_staleness_ms = default_position_staleness_ms;
    uint64_t rate_capacity = default_rate_capacity;
    uint64_t rate_refill = default_rate_refill_per_s;
    uint64_t feeder_rate_capacity = default_feeder_rate_capacity;
    uint64_t feeder_rate_refill = default_feeder_rate_refill_per_s;
    auto duplicate_identity_policy = default_duplicate_identity_policy;
    uint64_t db_write_failure_disconnect_secs = default_db_write_failure_disconnect_secs;
    uint64_t db_write_failure_recovery_grace_secs = default_db_write_failure_recovery_grace_secs;
    uint64_t db_write_failure_recovery_backoff_max = default_db_write_failure_recovery_backoff_max;
    unsigned int tls_handshake_timeout_ms = default_tls_handshake_timeout_ms;
    std::size_t max_concurrent_handshakes = default_max_concurrent_handshakes;
    std::string ca_public_key;
    std::string server_private_key;
    std::string server_public_key;
    std::string crl_file;
    try
    {
        Json::Value config;
        configfile >> config;

        if (config.isMember("log_level"))
        {
            flight_safety_system::log::set_level(config["log_level"].asString());
        }

        auto cfg_require = [&](const char *path, const Json::Value &node, const char *key) -> bool {
            if (!node.isMember(key) || node[key].asString().empty())
            {
                FSS_LOG_ERROR("server", "Missing required config field: " << path << "." << key);
                return false;
            }
            return true;
        };
        bool cfg_ok = true;
        if (!config.isMember("port"))
        {
            FSS_LOG_ERROR("server", "Missing required config field: port");
            cfg_ok = false;
        }
        cfg_ok &= cfg_require("postgres", config["postgres"], "host");
        cfg_ok &= cfg_require("postgres", config["postgres"], "user");
        cfg_ok &= cfg_require("postgres", config["postgres"], "pass");
        cfg_ok &= cfg_require("postgres", config["postgres"], "db");
        cfg_ok &= cfg_require("ssl", config["ssl"], "ca_public_key");
        cfg_ok &= cfg_require("ssl", config["ssl"], "server_private_key");
        cfg_ok &= cfg_require("ssl", config["ssl"], "server_public_key");
        if (!cfg_ok)
        {
            return 1;
        }

        uint16_t listen_port_u16 = 0;
        if (!read_json_tcp_port(config["port"], "server", "config field port", listen_port_u16))
        {
            return 1;
        }
        listen_port = listen_port_u16;
        if (config["postgres"].isMember("port"))
        {
            uint16_t pg_port_u16 = 0;
            if (!read_json_tcp_port(config["postgres"]["port"], "server", "config field postgres.port", pg_port_u16))
            {
                return 1;
            }
            pg_port = pg_port_u16;
        }
        pg_host = config["postgres"]["host"].asString();
        pg_user = config["postgres"]["user"].asString();
        pg_pass = flight_safety_system::secure_string(config["postgres"]["pass"].asString());
        pg_db = config["postgres"]["db"].asString();
        if (config.isMember("db_queue_depth"))
        {
            db_queue_depth = config["db_queue_depth"].asUInt();
        }
        if (config.isMember("client_timeout"))
        {
            client_timeout_sec = config["client_timeout"].asUInt64();
        }
        if (client_timeout_sec == 0)
        {
            /* isTimedOut() severs an identified client
             * client_timeout_ms after its last RTT response; 0 makes that
             * deadline expire one tick after identify, so checkTimeouts() severs
             * every identified aircraft on every 1 s sweep -- a fleet-wide
             * disconnect/reconnect loop. */
            FSS_LOG_WARN("server", "client_timeout must be > 0 (0 disconnects every identified client almost "
                                   "immediately); using default "
                                       << default_client_timeout_sec);
            client_timeout_sec = default_client_timeout_sec;
        }
        if (config.isMember("identify_timeout"))
        {
            identify_timeout_sec = config["identify_timeout"].asUInt64();
        }
        if (identify_timeout_sec == 0)
        {
            /* isTimedOut() prunes an unidentified client identify_timeout_ms
             * after activation; 0 prunes it before it can ever complete the
             * identify handshake, so no client can ever connect. */
            FSS_LOG_WARN("server",
                         "identify_timeout must be > 0 (0 prunes every client before it can identify); using default "
                             << default_identify_timeout_sec);
            identify_timeout_sec = default_identify_timeout_sec;
        }
        if (config.isMember("position_staleness_ms"))
        {
            position_staleness_ms = config["position_staleness_ms"].asUInt64();
        }
        if (config.isMember("message_rate_capacity"))
        {
            rate_capacity = config["message_rate_capacity"].asUInt64();
        }
        if (rate_capacity == 0)
        {
            /* rate_limiter's token bucket saturates at max_tokens == 0
             * (rate-limiter.hpp), so it can never grant a token -- every
             * rate-limited message from every client is dropped forever. This is
             * silent at the liveness layer: rtt_response is exempt from rate
             * limiting (todo/37), so the aircraft still looks healthily
             * connected while zero positions/status/search reports get through. */
            FSS_LOG_WARN("server", "message_rate_capacity must be > 0 (0 drops every rate-limited message forever); "
                                   "using default "
                                       << default_rate_capacity);
            rate_capacity = default_rate_capacity;
        }
        if (config.isMember("message_rate_refill"))
        {
            rate_refill = config["message_rate_refill"].asUInt64();
        }
        if (rate_refill == 0)
        {
            /* The refill_per_s > 0 branch in rate_limiter::consume() never runs
             * (rate-limiter.hpp), so once the initial bucket drains, all
             * rate-limited traffic is dropped forever -- the same silent hazard
             * as message_rate_capacity == 0, just delayed until the burst
             * capacity is used up. */
            FSS_LOG_WARN("server", "message_rate_refill must be > 0 (0 permanently drains the rate-limit bucket "
                                   "once it empties); using default "
                                       << default_rate_refill_per_s);
            rate_refill = default_rate_refill_per_s;
        }
        /* todo/97: separate, higher limits for non-aircraft clients, which relay
         * many aircraft over one connection. Zero is rejected for the same
         * reasons as the aircraft limits above. */
        if (config.isMember("feeder_message_rate_capacity"))
        {
            feeder_rate_capacity = config["feeder_message_rate_capacity"].asUInt64();
        }
        if (feeder_rate_capacity == 0)
        {
            FSS_LOG_WARN("server", "feeder_message_rate_capacity must be > 0 (0 drops every feeder message forever); "
                                   "using default "
                                       << default_feeder_rate_capacity);
            feeder_rate_capacity = default_feeder_rate_capacity;
        }
        if (config.isMember("feeder_message_rate_refill"))
        {
            feeder_rate_refill = config["feeder_message_rate_refill"].asUInt64();
        }
        if (feeder_rate_refill == 0)
        {
            FSS_LOG_WARN("server", "feeder_message_rate_refill must be > 0 (0 permanently drains the feeder bucket "
                                   "once it empties); using default "
                                       << default_feeder_rate_refill_per_s);
            feeder_rate_refill = default_feeder_rate_refill_per_s;
        }
        if (config.isMember("duplicate_identity_policy"))
        {
            std::string policy_str = config["duplicate_identity_policy"].asString();
            if (policy_str == "reject_newcomer")
            {
                duplicate_identity_policy = flight_safety_system::server::duplicate_identity_reject_newcomer;
            }
            else if (policy_str == "evict_oldest")
            {
                duplicate_identity_policy = flight_safety_system::server::duplicate_identity_evict_oldest;
            }
            else
            {
                FSS_LOG_ERROR("server", "Invalid duplicate_identity_policy '" << policy_str
                                                                              << "'; using default (reject_newcomer)");
            }
        }
        /* Renamed from db_write_failure_disconnect_ticks (todo/70): the value
         * always meant seconds — it is documented in seconds and its sibling
         * has always been named _secs — but until the threshold was measured
         * against a clock it was really counting loop iterations, and the old
         * name was the only place the tree admitted that. The old key is still
         * accepted so an existing deployment's config keeps working; the new
         * one wins if both are present. */
        if (config.isMember("db_write_failure_disconnect_secs"))
        {
            db_write_failure_disconnect_secs = config["db_write_failure_disconnect_secs"].asUInt64();
            if (config.isMember("db_write_failure_disconnect_ticks"))
            {
                FSS_LOG_WARN("server", "both db_write_failure_disconnect_secs and the deprecated "
                                       "db_write_failure_disconnect_ticks are set; using the former ("
                                           << db_write_failure_disconnect_secs << ")");
            }
        }
        else if (config.isMember("db_write_failure_disconnect_ticks"))
        {
            db_write_failure_disconnect_secs = config["db_write_failure_disconnect_ticks"].asUInt64();
            FSS_LOG_WARN("server", "db_write_failure_disconnect_ticks is deprecated; rename it to "
                                   "db_write_failure_disconnect_secs (the value is unchanged: "
                                       << db_write_failure_disconnect_secs << "s)");
        }
        if (config.isMember("db_write_failure_recovery_grace_secs"))
        {
            db_write_failure_recovery_grace_secs = config["db_write_failure_recovery_grace_secs"].asUInt64();
        }
        if (config.isMember("db_write_failure_recovery_backoff_max"))
        {
            db_write_failure_recovery_backoff_max = config["db_write_failure_recovery_backoff_max"].asUInt64();
        }
        if (db_write_failure_recovery_backoff_max == 0)
        {
            /* A multiplier of 0 would mean a recovery grace of 0 -- readmitting
             * the fleet on the first quiet tick, which is the opposite of what
             * this setting is for. 1, not 0, is how the back-off is disabled. */
            FSS_LOG_WARN("server", "db_write_failure_recovery_backoff_max must be > 0 (1 disables the back-off); "
                                   "using default "
                                       << default_db_write_failure_recovery_backoff_max);
            db_write_failure_recovery_backoff_max = default_db_write_failure_recovery_backoff_max;
        }
        if (config.isMember("tls_handshake_timeout_ms"))
        {
            tls_handshake_timeout_ms = config["tls_handshake_timeout_ms"].asUInt();
        }
        if (tls_handshake_timeout_ms == 0)
        {
            /* gnutls treats a 0 ms handshake timeout as "never time out", which
             * re-opens the stalled-handshake DoS this setting exists to close. */
            FSS_LOG_WARN("server",
                         "tls_handshake_timeout_ms must be > 0 (0 disables the handshake timeout); using default "
                             << default_tls_handshake_timeout_ms);
            tls_handshake_timeout_ms = default_tls_handshake_timeout_ms;
        }
        if (config.isMember("max_concurrent_handshakes"))
        {
            max_concurrent_handshakes = config["max_concurrent_handshakes"].asUInt();
        }
        if (max_concurrent_handshakes == 0)
        {
            /* A bound of 0 would refuse every incoming connection. */
            FSS_LOG_WARN("server",
                         "max_concurrent_handshakes must be > 0; using default " << default_max_concurrent_handshakes);
            max_concurrent_handshakes = default_max_concurrent_handshakes;
        }
        ca_public_key = config["ssl"]["ca_public_key"].asString();
        server_private_key = config["ssl"]["server_private_key"].asString();
        server_public_key = config["ssl"]["server_public_key"].asString();
        if (config["ssl"].isMember("crl_file"))
        {
            crl_file = config["ssl"]["crl_file"].asString();
        }
    }
    catch (const Json::Exception &e)
    {
        FSS_LOG_ERROR("server", "Invalid configuration in " << conf_file << ": " << e.what());
        return 1;
    }

    auto dbc = std::make_shared<flight_safety_system::server::db_connection>(pg_host, pg_port, pg_user,
                                                                             std::move(pg_pass), pg_db);

    if (!dbc->isConnected())
    {
        FSS_LOG_ERROR("server", "Failed to connect to database; aborting");
        return 1;
    }

    /* Before anything is allocated and long before the listener binds: a
     * database missing a column we write is not a degraded server, it is a
     * fleet-wide sever waiting for the first command dispatch to trip the
     * fail-safe. Refuse here, where it costs one restart
     * (docs/decisions/73-startup-schema-verification.md). */
    if (!dbc->verifySchema())
    {
        FSS_LOG_ERROR("server", "Database schema check failed; aborting");
        return 1;
    }

    /* Shared by sink and probe, both called only on the write worker. Keep
     * recovery alive while degraded (only probes remain), without making the
     * command poller wait for the write connection or its mutex. */
    auto next_write_check = std::chrono::steady_clock::time_point{};
    auto check_write_connection = [dbc, &next_write_check]() -> void {
        auto now = std::chrono::steady_clock::now();
        if (now >= next_write_check)
        {
            dbc->tryReconnectWriteIfNeeded();
            next_write_check = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        }
    };
    flight_safety_system::server::db_write_sink sink =
        [dbc, check_write_connection](const flight_safety_system::server::db_write_task &task) -> void {
        check_write_connection();
        std::visit(
            flight_safety_system::server::overloaded{
                [&](const flight_safety_system::server::rtt_write &w) -> void { dbc->recordRtt(w.asset_id, w.rtt_ms); },
                [&](const flight_safety_system::server::position_write &w) -> void {
                    dbc->recordPosition(w.asset_id, w.latitude, w.longitude, w.altitude, w.gps_fix_valid);
                },
                [&](const flight_safety_system::server::status_write &w) -> void {
                    dbc->recordStatus(w.asset_id, w.bat_percent, w.bat_mah_used, w.bat_voltage);
                },
                [&](const flight_safety_system::server::search_status_write &w) -> void {
                    dbc->recordSearchStatus(w.asset_id, w.search_id, w.completed, w.total);
                },
                [&](const flight_safety_system::server::command_dispatch_write &w) -> void {
                    dbc->recordCommandDispatch(w.command_dbid, w.dispatch_id);
                },
                [&](const flight_safety_system::server::identity_event_write &w) -> void {
                    dbc->recordIdentityEvent(w);
                },
                [&](const flight_safety_system::server::command_ack_write &w) -> void {
                    dbc->recordCommandAck(w.command_dbid, w.ack_state, w.ack_timestamp, w.ack_reason);
                },
            },
            task);
    };
    /* The fail-safe's recovery evidence (todo/78). Runs on the write queue's
     * worker thread — the only thread that touches the write connection, and
     * one that is already allowed to block on it — so the main loop's
     * no-synchronous-DB contract (decision 46) is untouched: it only ever sets
     * a flag. */
    flight_safety_system::server::db_probe_fn probe = [dbc, check_write_connection]() -> bool {
        check_write_connection();
        return dbc->probeWrite();
    };
    auto writer = std::make_shared<flight_safety_system::server::db_write_queue>(db_queue_depth, sink, probe);

    auto clients = std::make_shared<server_clients>();
    constexpr int msec_per_sec = 1000;
    clients->setClientTimeoutMs(client_timeout_sec * msec_per_sec);
    clients->setClientIdentifyTimeoutMs(identify_timeout_sec * msec_per_sec);
    clients->setClientStalenessMs(position_staleness_ms);
    clients->setClientRateLimits(rate_capacity, rate_refill);
    clients->setClientFeederRateLimits(feeder_rate_capacity, feeder_rate_refill);
    clients->setDuplicateIdentityPolicy(duplicate_identity_policy);

    std::shared_ptr<flight_safety_system::transport::fss_listen> listen;
    FSS_LOG_INFO("server", "Starting fss server in TLS mode");
    if (!crl_file.empty())
    {
        FSS_LOG_INFO("server", "CRL file configured: " << crl_file);
    }
    flight_safety_system::transport::fss_connect_cb connect_cb =
        [dbc, writer, &clients](const std::shared_ptr<flight_safety_system::transport::fss_connection> &conn) -> bool {
#ifdef DEBUG
        std::cout << "New client connected" << std::endl;
#endif
        clients->clientConnected(
            std::make_shared<flight_safety_system::server::fss_client>(conn, dbc.get(), writer, clients.get()));
        return true;
    };
    listen = std::make_shared<flight_safety_system::transport_ssl::fss_listen>(
        listen_port, connect_cb, ca_public_key, server_private_key, server_public_key, crl_file,
        tls_handshake_timeout_ms, max_concurrent_handshakes);
    if (!listen->isListening())
    {
        /* Without a listener no aircraft can ever connect, yet the process
         * would look healthy to its supervisor. Exit so it is restarted, as
         * for the database checks above. */
        FSS_LOG_ERROR("server", "Failed to listen on port " << listen_port << "; aborting");
        return 1;
    }

    /* Main-loop DB contract: the loop below must make NO synchronous DB
     * round-trips. Reads are handled exclusively by the command_poller
     * thread below, which caches results: pending commands and SMM settings
     * on each fss_client, and the active-server-list message on
     * server_clients. The poller also owns the reconnect health checks
     * (todo/46): db_ping is a live SELECT 1, and on a black-holed connection
     * it blocks for the full in-flight TCP timeout, which must stall the
     * poller (caches go stale), never command dispatch. The loop only calls
     * sendCommand()/sendSMMSettings()/broadcastMsg() (all read caches),
     * write-queue enqueues (async), and in-memory bookkeeping. A DB stall
     * therefore cannot block heartbeats, timeout monitoring, or command
     * dispatch.
     *
     * Split tick: sendCommand runs every command_poll_ms so safety-critical
     * commands (TERM, DISARM) reach aircraft in <=100ms instead of <=1s.
     * Per-second tasks (RTT, timeout sweep) and per-15s tasks (server list,
     * SMM settings) retain their original cadence via the tick counter. */
    constexpr int command_poll_ms = flight_safety_system::server::command_poll_ms;
    static_assert(1000 % command_poll_ms == 0, "command_poll_ms must evenly divide 1000 to avoid tick skew");
    static_assert(1000 / command_poll_ms > 0, "command_poll_ms must be <= 1000ms");

    constexpr int usec_per_msec = 1000;
    constexpr int ticks_per_sec = 1000 / command_poll_ms;
    constexpr int send_config_period_ticks = 15 * ticks_per_sec;
    constexpr int config_poll_slice_ms = 100;
    std::atomic<bool> poll_running{true};
    std::thread command_poller([&clients, &dbc, &poll_running, command_poll_ms]() -> void {
        flight_safety_system::exception_guard poll_guard("server", "pollCommands");
        uint64_t poll_counter = 0;
        while (poll_running.load())
        {
            poll_guard.run([&]() -> void {
                /* Reconnect health checks live here, not on the main loop
                 * (todo/46): db_ping is a synchronous SELECT 1, and its
                 * black-holed worst case must degrade to stale caches, not
                 * stalled command dispatch. Reconnect-before-read so a
                 * recovered connection serves this same tick. */
                if ((poll_counter % ticks_per_sec) == 0)
                {
                    dbc->tryReconnectReadIfNeeded();
                }
                clients->pollCommands(dbc.get());
                /* Retirement enforcement for already-identified sessions
                 * (todo/80). Once a second, not every tick: retirement is an
                 * administrative act, so a second of latency costs nothing,
                 * and at 100 ms it would double this poller's query rate to
                 * chase an event that happens a handful of times a year. The
                 * socket shutdown is the main loop's job — pollRetiredAssets
                 * only records who to sever. Thread joins run on the cleanup worker.
                 * Worst case observed-to-severed is therefore this second plus
                 * the main loop's next 100 ms tick. */
                if ((poll_counter % ticks_per_sec) == 0)
                {
                    clients->pollRetiredAssets(dbc.get());
                }
            });
            poll_counter++;
            std::this_thread::sleep_for(std::chrono::milliseconds(command_poll_ms));
        }
    });

    /* Config reads (todo/91) get their own thread so the command poller never
     * waits behind them. refreshSmmSettings is one SELECT per identified
     * client, so with N aircraft it holds the read connection for ~N round
     * trips every 15 s; run on the command poller that stalled TERM/DISARM
     * delivery for the whole refresh. Here it only contends for read_lock one
     * query at a time, so the poller waits at most about one round trip. The
     * main loop still never touches the DB. First refresh happens immediately
     * so the caches are primed at startup. */
    std::thread config_poller([&clients, &dbc, &poll_running, config_poll_slice_ms]() -> void {
        flight_safety_system::exception_guard config_guard("server", "refreshConfig");
        uint64_t slices = 0;
        while (poll_running.load())
        {
            if ((slices % (send_config_period_ticks)) == 0)
            {
                config_guard.run([&]() -> void {
                    /* nullptr = the read failed (partial/truncated): keep the
                     * previous good cache and skip this refresh round entirely
                     * — the same both-skipped outcome the old database_error
                     * unwind gave, but as an explicit status (todo/24). */
                    if (auto server_list = flight_safety_system::server::build_server_list_msg(dbc.get()))
                    {
                        clients->setCachedServerList(std::move(server_list));
                        clients->refreshSmmSettings();
                    }
                });
            }
            slices++;
            /* Short slices so shutdown joins promptly. */
            std::this_thread::sleep_for(std::chrono::milliseconds(config_poll_slice_ms));
        }
    });

    /* Deadline-based, not usleep-plus-a-tick-counter (todo/70). The loop period
     * is the sleep PLUS whatever the body took — sendCommand() fans out over
     * every client, and once a second cleanupRemovableClients() hands departing
     * clients to the cleanup worker — and usleep returns early on a signal,
     * since the handlers install with sa_flags = 0 and the CRL reload wants that. So a
     * counter drifted in both directions and "every second" really meant "every
     * tenth iteration, whenever those happened". Each schedule advances by its
     * own period after firing, so a slow or interrupted tick changes when work
     * is observed and never accumulates skew. Same shape as
     * examples/fake_client.cpp's loop, which documents the failure mode for its
     * own intervals. */
    constexpr uint64_t ms_per_sec = 1000;
    constexpr uint64_t send_config_period_ms = 15 * ms_per_sec;
    flight_safety_system::MonotonicClock loop_clock;
    /* First deadlines one period out, so the first pass of each task happens
     * after one sleep exactly as the tick counter arranged. */
    uint64_t next_send_ms = loop_clock.now_ms() + command_poll_ms;
    uint64_t next_second_ms = next_send_ms;
    uint64_t next_config_ms = next_send_ms;
    flight_safety_system::exception_guard tick_guard("server", "main loop tick");
    while (running == 1)
    {
        if (reload_crl == 1)
        {
            reload_crl = 0;
            FSS_LOG_INFO("server", "SIGHUP received — reloading CRL");
            /* The listener is not rebuilt: each new connection loads the CRL
             * file fresh during its TLS handshake (see setupSession), so new
             * connections already honour an updated CRL. Tearing down and
             * rebinding the listener here only risks a window with no listener
             * (or, on a failed rebind, a dead listener). We only need to drop
             * already-established sessions whose certs are now revoked. */
            if (!crl_file.empty())
            {
                auto disconnected = clients->disconnectRevokedClients(crl_file);
                FSS_LOG_INFO("server", "CRL reload complete: disconnected " << disconnected << " revoked session(s)");
            }
            else
            {
                FSS_LOG_INFO("server", "CRL reload: no CRL file configured; nothing to do");
            }
        }
        uint64_t now_ms = loop_clock.now_ms();
        if (now_ms < next_send_ms)
        {
            usleep(static_cast<useconds_t>((next_send_ms - now_ms) * usec_per_msec));
            /* Round again rather than falling through: a signal can cut that
             * sleep short, and the top of the loop is where a SIGHUP's CRL
             * reload and a SIGTERM's shutdown are noticed. Whatever remains of
             * the period is slept on the next pass. */
            continue;
        }
        /* Decided before the body so the body cannot influence which tasks this
         * pass owns. */
        const bool do_per_second = now_ms >= next_second_ms;
        const bool do_per_config_period = now_ms >= next_config_ms;
        tick_guard.run([&]() -> void {
            clients->sendCommand();
            /* Every tick, not once a second (todo/80): the poller found these
             * sessions up to a second ago, and the whole point of the split is
             * that socket shutdown runs promptly. Blocking thread joins are
             * deferred to the cleanup worker. On most ticks the list is empty,
             * costing only one uncontended mutex acquisition. */
            clients->disconnectRetiredClients();
            if (do_per_second)
            {
                clients->cleanupRemovableClients();
                clients->checkTimeouts();
                clients->sendRTTRequest();
                using flight_safety_system::server::db_failsafe;
                static uint64_t last_failure_count = 0;
                static uint64_t last_command_dropped = 0;
                static db_failsafe failsafe(db_write_failure_disconnect_secs, db_write_failure_recovery_grace_secs,
                                            db_write_failure_recovery_backoff_max);
                uint64_t current_failures = writer->write_failure_count();
                if (current_failures != last_failure_count)
                {
                    FSS_LOG_ERROR("server", "DB write failures since start: " << current_failures << " (was "
                                                                              << last_failure_count << ")");
                    last_failure_count = current_failures;
                }
                uint64_t current_command_dropped = writer->command_dropped_count();
                if (current_command_dropped != last_command_dropped)
                {
                    FSS_LOG_ERROR("server", "command DB writes dropped since start: "
                                                << current_command_dropped << " (was " << last_command_dropped << ")");
                    last_command_dropped = current_command_dropped;
                }
                /* todo/45+47: one fail-safe for both triggers. On a trip the
                 * gate goes up *before* the severance so no connection can
                 * slip between the snapshot and the gate (see
                 * server_clients::degraded_); it stays up until the write
                 * queue has drained and been quiet for the recovery grace,
                 * so aircraft get one latched comms-loss event instead of a
                 * disconnect/reconnect flap into the same unhealthy server.
                 * Recovery logs at ERROR like the trip: supervision watching
                 * for the fail-safe must see both edges at one level. */
                /* Only the report throttle lives here; how long the server has
                 * been degraded is db_failsafe::degradedAgeSecs(), measured
                 * against the same clock the decision was made on. */
                static uint64_t last_degraded_report_ms = 0;
                const db_failsafe::db_health_counters counters{current_failures, current_command_dropped,
                                                               writer->probe_success_count(),
                                                               writer->probe_failure_count(), writer->pending_count()};
                switch (failsafe.tick(counters))
                {
                    case db_failsafe::event::tripped: {
                        last_degraded_report_ms = now_ms;
                        clients->setDegraded(true);
                        auto severed = clients->disconnectAll();
                        bool dropped = failsafe.reason() == db_failsafe::trip_reason::command_drop;
                        /* Name how long the incident had been running: with the
                         * threshold now measured against a clock rather than a
                         * tick count (todo/70), the operator can tell a
                         * just-over-threshold trip from one that had been
                         * failing for a minute. Only meaningful for the
                         * sustained-failure path — a command drop trips on the
                         * first occurrence, with no incident to age. */
                        FSS_LOG_ERROR("server",
                                      "DB fail-safe tripped ("
                                          << (dropped ? "a command dispatch/ack DB write was dropped — audit "
                                                        "state destroyed"
                                                      : "sustained DB write failures")
                                          << (dropped ? std::string{}
                                                      : " over " + std::to_string(failsafe.incidentAgeSecs()) + "s")
                                          << "); severed " << severed
                                          << " connection(s) and refusing new sessions until the write "
                                             "queue drains and stays quiet");
                        break;
                    }
                    case db_failsafe::event::recovered:
                        clients->setDegraded(false);
                        /* States the evidence, not just the silence: a probe
                         * write actually succeeded on the connection that
                         * failed. The e2e suite matches this line on its
                         * "DB fail-safe recovered" prefix only. */
                        /* The window the episode actually cleared, which after a
                         * repeat trip is a multiple of the configured grace
                         * (todo/81), not the configured value itself. */
                        FSS_LOG_ERROR("server", "DB fail-safe recovered: write queue drained, quiet for "
                                                    << failsafe.recoveryGraceSecs()
                                                    << "s, and a probe write succeeded; accepting sessions again");
                        break;
                    case db_failsafe::event::none: break;
                }
                if (failsafe.degraded())
                {
                    /* A permanently dead database now leaves the server
                     * degraded indefinitely — correctly, but silently unless
                     * this says so. Rate-limited to once a minute; the trip
                     * line above is the loud edge. */
                    constexpr uint64_t degraded_report_period_ms = 60 * ms_per_sec;
                    if ((now_ms - last_degraded_report_ms) >= degraded_report_period_ms)
                    {
                        last_degraded_report_ms = now_ms;
                        std::string probe_error = writer->last_probe_error();
                        /* Reports the counters rather than diagnosing which
                         * condition is unmet: the fail-safe owns that decision
                         * and these are the numbers it decided on. */
                        FSS_LOG_ERROR(
                            "server",
                            "DB fail-safe still degraded after "
                                << failsafe.degradedAgeSecs()
                                << "s; sessions stay refused until the write queue is drained, quiet for "
                                << failsafe.recoveryGraceSecs() << "s and a probe write has succeeded (queue depth="
                                << writer->pending_count() << ", probe successes=" << writer->probe_success_count()
                                << ", failures=" << writer->probe_failure_count()
                                << ", inconclusive=" << writer->probe_inconclusive_count() << ", last probe error: "
                                << (probe_error.empty() ? std::string{"none"} : probe_error) << ")");
                    }
                }
                /* Ask for the next probe. Nothing happens here but a flag and a
                 * notify; the write queue's worker runs it once its deque is
                 * empty, so the answer describes the drained state the recovery
                 * rule asks about. False whenever the server is healthy, which
                 * is what keeps this free in normal operation. */
                if (failsafe.wantsProbe())
                {
                    writer->requestProbe();
                }
            }
            if (do_per_config_period)
            {
                /* Cache-only: the poller builds the server list and refreshes
                 * the per-client SMM settings. Empty cache (startup race with
                 * the poller's first pass) just skips one broadcast; clients
                 * also receive the list directly at identify time. */
                auto server_list = clients->getCachedServerList();
                if (server_list != nullptr)
                {
                    clients->broadcastMsg(server_list);
                }
                clients->sendSMMSettings();
            }
        });
        /* Advance each schedule that fired. Normally one period; if the body
         * overran, skip the missed slots instead of firing them back to back —
         * a catch-up burst would redispatch the same command repeatedly and
         * hand the fail-safe a run of zero-length seconds, which is the drift
         * this loop exists to remove, in the other direction. */
        const uint64_t after_ms = loop_clock.now_ms();
        auto advance = [after_ms](uint64_t &next, uint64_t period) -> void {
            next += period;
            if (next <= after_ms)
            {
                next = after_ms + period;
            }
        };
        advance(next_send_ms, command_poll_ms);
        if (do_per_second)
        {
            advance(next_second_ms, ms_per_sec);
        }
        if (do_per_config_period)
        {
            advance(next_config_ms, send_config_period_ms);
        }
    }

    /* Explicit shutdown ordering: stop accepting, then stop the command
     * poller (which holds dbc), then tear down clients, then the write
     * queue, then the DB connection. */
    listen.reset();
    poll_running.store(false);
    command_poller.join();
    config_poller.join();
    clients.reset();
    writer->stop();
    writer.reset();
    dbc.reset();
}
