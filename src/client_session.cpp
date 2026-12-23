#include "fss-transport.hpp"
#include "fss.hpp"
#include "fss-log.hpp"
#include "fss-server.hpp"
#include "json-config.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <iterator>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

namespace fss = flight_safety_system;

static auto is_valid_coordinate(double latitude, double longitude) -> bool
{
    return std::isfinite(latitude) && std::isfinite(longitude) && latitude >= -90.0 && latitude <= 90.0 &&
           longitude >= -180.0 && longitude <= 180.0;
}

constexpr uint64_t sec_to_msec = 1000;
/* Staleness-discard escalation: first discard logs WARN; the Nth consecutive
 * (and every Mth after) logs an ERROR naming the suspected clock skew, so a
 * persistently skewed client is unmistakable without a per-message WARN drip. */
constexpr uint64_t staleness_escalation_threshold = 10;
constexpr uint64_t staleness_escalation_interval = 100;
/* While discarding continues, repeat the ERROR at least this often regardless
 * of report rate, so a slow reporter's connected-but-no-positions state stays
 * visible (todo/99). */
constexpr uint64_t staleness_repeat_log_ms = 60000;
/* How often to repeat the "still no GPS fix" warning while an outage lasts.
 * The edges are always logged; this only stops a long outage from going silent
 * between them. */
constexpr uint64_t no_fix_log_interval = 100;
/* RTT clock-offset smoothing (todo/17 item 3). A sample's error is bounded by
 * half the round trip, so a link slower than this yields an estimate too coarse
 * to trust for the staleness window — drop it rather than poison the average. */
constexpr uint64_t max_rtt_for_clock_offset_ms = 5000;
/* EWMA weight: each new sample moves the smoothed offset by 1/N of the gap, so
 * jitter is damped while genuine drift is still tracked. */
constexpr int64_t clock_offset_smoothing_divisor = 4;

fss::server::smm_settings::smm_settings(std::string t_address, fss::secure_string t_username,
                                        fss::secure_string t_password)
    : address(std::move(t_address)), username(std::move(t_username)), password(std::move(t_password))
{
}

auto fss::server::smm_settings::getAddress() -> std::string
{
    return this->address;
}
auto fss::server::smm_settings::getUsername() -> const fss::secure_string &
{
    return this->username;
}
auto fss::server::smm_settings::getPassword() -> const fss::secure_string &
{
    return this->password;
}

fss::server::fss_server_details::fss_server_details(std::string t_address, uint16_t t_port)
    : address(std::move(t_address)), port(t_port)
{
}

auto fss::server::fss_server_details::getAddress() -> std::string
{
    return this->address;
}
auto fss::server::fss_server_details::getPort() -> uint16_t
{
    return this->port;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
fss::server::asset_command::asset_command(uint64_t t_dbid, uint64_t t_timestamp, const std::string &t_cmd,
                                          double t_latitude, double t_longitude, uint32_t t_altitude,
                                          bool t_altitude_valid)
    : dbid(t_dbid), timestamp(t_timestamp), latitude(t_latitude), longitude(t_longitude), altitude(t_altitude),
      altitude_valid(t_altitude_valid)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    if (t_cmd == "RTL")
    {
        this->command = transport::asset_command_rtl;
    }
    else if (t_cmd == "HOLD")
    {
        this->command = transport::asset_command_hold;
    }
    else if (t_cmd == "GOTO")
    {
        this->command = transport::asset_command_goto;
    }
    else if (t_cmd == "RON")
    {
        this->command = transport::asset_command_resume;
    }
    else if (t_cmd == "DISARM")
    {
        this->command = transport::asset_command_disarm;
    }
    else if (t_cmd == "ALT")
    {
        this->command = transport::asset_command_altitude;
    }
    else if (t_cmd == "TERM")
    {
        this->command = transport::asset_command_terminate;
    }
    else if (t_cmd == "MAN")
    {
        this->command = transport::asset_command_manual;
    }
    else
    {
        FSS_LOG_ERROR("server", "Unrecognised command string from DB: '" << t_cmd << "' (dbid=" << t_dbid << ")");
    }
}

auto fss::server::asset_command::getDBId() -> uint64_t
{
    return this->dbid;
}
auto fss::server::asset_command::getTimeStamp() -> uint64_t
{
    return this->timestamp;
}
auto fss::server::asset_command::getCommand() -> fss::transport::fss_asset_command
{
    return this->command;
}
auto fss::server::asset_command::getLatitude() -> double
{
    return this->latitude;
}
auto fss::server::asset_command::getLongitude() -> double
{
    return this->longitude;
}
auto fss::server::asset_command::getAltitude() -> uint32_t
{
    return this->altitude;
}
auto fss::server::asset_command::isAltitudeValid() -> bool
{
    return this->altitude_valid;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
fss::server::fss_client_rtt::fss_client_rtt(uint64_t t_timestamp, uint64_t t_reqid)
    : timestamp(t_timestamp), reqid(t_reqid)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
}

auto fss::server::fss_client_rtt::getTimeStamp() -> uint64_t
{
    return this->timestamp;
}
auto fss::server::fss_client_rtt::getRequestId() -> uint64_t
{
    return this->reqid;
}

static auto identity_evidence(const std::shared_ptr<fss::transport::fss_connection> &connection) -> std::string
{
    Json::Value evidence(Json::objectValue);
    for (const auto &[key, value] : connection->peerEvidence())
    {
        evidence[key] = value.substr(0, 512);
    }
    evidence["session_id"] = fss::server::identity_uuid();
    Json::StreamWriterBuilder builder;
    builder["indentation"] = "";
    return Json::writeString(builder, evidence);
}

fss::server::fss_client::fss_client(const std::shared_ptr<fss::transport::fss_connection> &t_conn, IDatabase *t_dbc,
                                    std::shared_ptr<db_write_queue> t_writer, fss_client_handler *t_handler)
    : fss_message_cb(t_conn), identity_evidence(::identity_evidence(t_conn)), dbc(t_dbc), writer(std::move(t_writer)),
      client_handler(t_handler)
{
    /* The connection's recv thread may already be running (it is started by
     * fss_connection_server::create before this client exists). The handler
     * is wired separately, via activate(), only after per-client config
     * (timeout, rate limits) has been applied — otherwise the recv thread
     * could deliver a message and touch msg_rate while it is being
     * reconfigured. Until then, inbound messages queue on the connection. */
}

void fss::server::fss_client::activate()
{
    std::scoped_lock lifecycle_guard(this->lifecycle_lock);
    if (this->disconnect_requested.load())
    {
        return;
    }
    {
        std::scoped_lock guard(this->client_lock);
        this->activated_ms = this->clock->now_ms();
        this->activated = true;
    }
    {
        /* Start the outbound writer thread (todo/21) before wiring the handler,
         * so it is ready for any send scheduled as a side effect of the first
         * flushed message. */
        std::scoped_lock guard(this->outbound_lock);
        if (!this->outbound_started && !this->outbound_stopping)
        {
            this->outbound_started = true;
            this->outbound_worker = std::thread(&fss_client::outboundWorkerRun, this);
        }
    }
    this->getConnection()->setHandler(this);
}

auto fss::server::fss_client::waitForOutboundWork() -> fss::server::fss_client::outbound_work
{
    std::unique_lock<std::mutex> lock(this->outbound_lock);
    this->outbound_cv.wait(lock, [this]() -> bool {
        return this->outbound_stopping || this->out_command_pending || this->out_rtt_pending || this->out_smm_pending ||
               this->pending_server_list_broadcast != nullptr || !this->pending_position_relay.empty() ||
               !this->pending_rtt_replies.empty();
    });
    outbound_work work;
    if (this->outbound_stopping)
    {
        work.stop = true;
        return work;
    }
    work.command = this->out_command_pending;
    work.rtt = this->out_rtt_pending;
    work.smm = this->out_smm_pending;
    this->out_command_pending = false;
    this->out_rtt_pending = false;
    this->out_smm_pending = false;
    work.rtt_replies = std::move(this->pending_rtt_replies);
    this->pending_rtt_replies.clear();
    work.server_list_broadcast = std::move(this->pending_server_list_broadcast);
    this->pending_server_list_broadcast = nullptr;
    work.position_relay.reserve(this->pending_position_relay.size());
    for (auto &entry : this->pending_position_relay)
    {
        work.position_relay.push_back(std::move(entry.frame));
    }
    this->pending_position_relay.clear();
    return work;
}

void fss::server::fss_client::outboundWorkerRun()
{
    for (;;)
    {
        auto work = this->waitForOutboundWork();
        /* Periodic sends are best-effort: anything not yet written is
         * re-scheduled on the next tick if the client survives, and a
         * disconnecting client has nothing left to say. Exit promptly on stop so
         * a join never waits on a send. */
        if (work.stop)
        {
            return;
        }
        /* Commands are the highest priority — send them before periodic RTT,
         * SMM settings, and broadcasts. */
        if (work.command)
        {
            this->sendCommand();
        }
        /* todo/96: after each send below, a command queued meanwhile goes out
         * before the next frame, so it waits for at most one in-flight send. */
        for (const auto request_id : work.rtt_replies)
        {
            this->sendMsg(std::make_shared<fss::transport::fss_message_rtt_response>(request_id));
            this->sendQueuedCommandNow();
        }
        if (work.rtt)
        {
            /* A fresh request per client: never a shared instance (see the C8
             * invariant on fss_connection::sendMsg). */
            this->sendRTTRequest(std::make_shared<fss::transport::fss_message_rtt_request>());
            this->sendQueuedCommandNow();
        }
        if (work.smm)
        {
            this->sendSMMSettings();
            this->sendQueuedCommandNow();
        }
        if (work.server_list_broadcast != nullptr)
        {
            /* Broadcast frames are pre-packed and shared read-only across
             * recipients; sendPacked copies and stamps this connection's id
             * (todo/55) rather than re-packing a decoded clone. */
            this->getConnection()->sendPacked(work.server_list_broadcast);
            this->sendQueuedCommandNow();
        }
        for (const auto &relay_msg : work.position_relay)
        {
            this->getConnection()->sendPacked(relay_msg);
            this->sendQueuedCommandNow();
        }
    }
}

void fss::server::fss_client::sendQueuedCommandNow()
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping || !this->out_command_pending)
        {
            return;
        }
        this->out_command_pending = false;
    }
    this->sendCommand();
}

void fss::server::fss_client::queueRTTReply(uint64_t request_id)
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        if (this->outbound_started)
        {
            if (this->pending_rtt_replies.size() >= max_pending_rtt_replies)
            {
                this->pending_rtt_replies.pop_front();
            }
            this->pending_rtt_replies.push_back(request_id);
            this->outbound_cv.notify_one();
            return;
        }
    }
    /* No worker (never activated): reply inline rather than lose it. */
    this->sendMsg(std::make_shared<fss::transport::fss_message_rtt_response>(request_id));
}

void fss::server::fss_client::queueCommandSend()
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        this->out_command_pending = true;
    }
    this->outbound_cv.notify_one();
}

void fss::server::fss_client::queueRTTRequest()
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        this->out_rtt_pending = true;
    }
    this->outbound_cv.notify_one();
}

void fss::server::fss_client::queueSMMSettings()
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        this->out_smm_pending = true;
    }
    this->outbound_cv.notify_one();
}

void fss::server::fss_client::queueServerListBroadcast(std::shared_ptr<const fss::transport::buf_len> packed)
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        this->pending_server_list_broadcast = std::move(packed);
    }
    this->outbound_cv.notify_one();
}

void fss::server::fss_client::queuePositionRelay(std::shared_ptr<const fss::transport::buf_len> packed,
                                                 relay_key subject_key)
{
    uint64_t dropped = 0;
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        if (subject_key.named())
        {
            /* Latest wins: a newer report for the same subject supersedes the
             * queued one. That is not loss (nothing newer is missing), so it is
             * not counted as a drop. */
            auto stale = std::find_if(this->pending_position_relay.begin(), this->pending_position_relay.end(),
                                      [subject_key](const pending_relay &e) -> bool { return e.key == subject_key; });
            if (stale != this->pending_position_relay.end())
            {
                this->pending_position_relay.erase(stale);
            }
        }
        if (this->pending_position_relay.size() >= max_pending_position_relay)
        {
            this->pending_position_relay.pop_front();
            dropped = ++this->position_relay_dropped;
        }
        this->pending_position_relay.push_back({subject_key, std::move(packed)});
    }
    this->outbound_cv.notify_one();
    /* Logged outside outbound_lock: getName() takes client_lock, and name is
     * guarded by that lock, not outbound_lock. */
    if (dropped == 1 || (dropped != 0 && dropped % 100 == 0))
    {
        FSS_LOG_WARN("server", "Position relay queue full for " << this->getName()
                                                                << ", dropping oldest. Total dropped: " << dropped);
    }
}

auto fss::server::fss_client::getPositionRelayDropped() -> uint64_t
{
    std::scoped_lock guard(this->outbound_lock);
    return this->position_relay_dropped;
}

void fss::server::fss_client::requestOutboundStop()
{
    {
        std::scoped_lock guard(this->outbound_lock);
        if (this->outbound_stopping)
        {
            return;
        }
        this->outbound_stopping = true;
    }
    this->outbound_cv.notify_all();
}

void fss::server::fss_client::stopOutboundWorker()
{
    this->requestOutboundStop();
    if (!this->outbound_worker.joinable())
    {
        return;
    }
    if (this->outbound_worker.get_id() == std::this_thread::get_id())
    {
        /* The worker must never join itself; detach so it can finish. This is
         * not expected (the worker only performs sends, never disconnects), but
         * mirrors the recv-thread guard in fss_connection::disconnect(). */
        this->outbound_worker.detach();
        this->outbound_worker = std::thread();
        return;
    }
    try
    {
        this->outbound_worker.join();
    }
    catch (const std::system_error &e)
    {
        FSS_LOG_ERROR("server", "outbound_worker.join() failed, detaching: " << e.what());
        this->outbound_worker.detach();
        this->outbound_worker = std::thread();
    }
}

void fss::server::fss_client::requestDisconnect()
{
    this->disconnect_requested.store(true);
    this->requestOutboundStop();
    if (auto active_conn = this->getConnection())
    {
        active_conn->shutdownSocket();
    }
}

void fss::server::fss_client::disconnect()
{
    /* Shutdown is nonblocking and precedes the lifecycle lock: activate()
     * can be flushing a DB-backed callback, or a send waiting on this socket.
     * The cleanup worker may wait here, but the main loop never does. */
    this->requestDisconnect();
    std::scoped_lock lifecycle_guard(this->lifecycle_lock);
    auto active_conn = this->getConnection();
    this->stopOutboundWorker();
    if (active_conn != nullptr)
    {
        active_conn->disconnect(); // joins the recv thread, then closes the fd
    }
    fss_message_cb::disconnect();
}

fss::server::fss_client::~fss_client()
{
    /* Single teardown entry point: disconnect() stops the worker (shutting the
     * socket down first so a blocked send returns) and clears the connection.
     * It is idempotent, so this is safe whether or not disconnect() was already
     * called. */
    fss_client::disconnect();
}

auto fss::server::fss_client::isAircraft() -> bool
{
    return this->aircraft;
}

auto fss::server::fss_client::getName() -> std::string
{
    std::scoped_lock guard(this->client_lock);
    return this->name;
}

void fss::server::fss_client::setPendingCommand(std::shared_ptr<fss::server::asset_command> cmd)
{
    std::scoped_lock guard(this->client_lock);
    this->pending_command = std::move(cmd);
}

void fss::server::fss_client::sendCommand()
{
    /* todo/35: the dbid/resend-window checks and validation run under
     * client_lock, but the send itself must not — a black-holed peer can
     * block sendMsg() for up to TCP_USER_TIMEOUT, and isTimedOut() (called
     * every main-loop tick, for every client) takes the same lock. Holding it
     * across the send would freeze the whole fleet's command cadence behind
     * one stuck peer. */
    std::shared_ptr<fss::transport::fss_message_asset_command> msg = nullptr;
    uint64_t ts = 0;
    uint64_t dbid = 0;
    std::string client_name;
    uint64_t prev_send_ts = 0;
    uint64_t prev_dbid = 0;
    {
        std::scoped_lock guard(this->client_lock);
        if (this->cached_asset_id.load() == 0)
        {
            return;
        }
        ts = this->clock->now_ms();
        auto ac = this->pending_command;
        if (ac == nullptr)
        {
            return;
        }
        client_name = this->name;
        constexpr int timeout_time = 10 * sec_to_msec;
        dbid = ac->getDBId();
        bool is_new_command = dbid != this->last_command_dbid;
        bool resend_window_expired = ts > (this->last_command_send_ts + timeout_time);
        if (!is_new_command && !resend_window_expired)
        {
            /* Same command we last handled and still inside the resend window. */
            return;
        }
        if (!is_new_command && dbid == this->terminally_acked_dbid)
        {
            /* The aircraft has told us what it did with this command on this
             * connection, so there is nothing left to say (todo/68). Redelivery
             * exists to cover a delivery the aircraft never acted on; once it
             * has reported actioned/superseded/rejected/noop, resending every
             * 10 s for the rest of the flight only produces command_ack_noop
             * traffic and keeps a protected DB write in flight.
             *
             * This does NOT assume the aircraft still holds the command later:
             * terminally_acked_dbid lives in the session, and an FMU that
             * restarts arrives on a new connection with a new session, where
             * identify-time dispatch delivers again and the resend loop runs
             * until that connection acks for itself. */
            return;
        }
        /* Mark a command as handled for the current resend window: applied on a
         * permanent validation rejection below (which can never succeed, so
         * re-evaluating it every tick would only spam the log). Deliberately
         * NOT applied on a transient send failure, which must stay eligible
         * for retry on the next send tick. */
        auto mark_handled = [this](uint64_t handled_ts, uint64_t handled_dbid) -> void {
            this->last_command_send_ts = handled_ts;
            this->last_command_dbid = handled_dbid;
        };
        auto command = ac->getCommand();
        if (command == fss::transport::asset_command_unknown)
        {
            mark_handled(ts, dbid);
            FSS_LOG_ERROR("server",
                          "Refusing to dispatch unknown command type to " << client_name << " (dbid=" << dbid << ")");
            return;
        }
        if (command == fss::transport::asset_command_goto &&
            !is_valid_coordinate(ac->getLatitude(), ac->getLongitude()))
        {
            mark_handled(ts, dbid);
            FSS_LOG_ERROR("server", "Refusing to dispatch GOTO command with invalid coordinates to "
                                        << client_name << " (dbid=" << dbid << ", lat=" << ac->getLatitude()
                                        << ", lon=" << ac->getLongitude() << ")");
            return;
        }
        if (command == fss::transport::asset_command_altitude && !ac->isAltitudeValid())
        {
            /* A NULL altitude must not dispatch as 0 — that is a
             * descend-to-ground instruction. */
            mark_handled(ts, dbid);
            FSS_LOG_ERROR("server", "Refusing to dispatch ALT command with NULL altitude to "
                                        << client_name << " (dbid=" << dbid << ")");
            return;
        }
        switch (command)
        {
            case fss::transport::asset_command_goto:
                msg = std::make_shared<fss::transport::fss_message_asset_command>(
                    command, ac->getTimeStamp(), ac->getLatitude(), ac->getLongitude());
                break;
            case fss::transport::asset_command_altitude:
                msg = std::make_shared<fss::transport::fss_message_asset_command>(command, ac->getTimeStamp(),
                                                                                  ac->getAltitude());
                break;
            default:
                msg = std::make_shared<fss::transport::fss_message_asset_command>(command, ac->getTimeStamp());
                break;
        }
        /* Stamp this server's identity for the operator action — the command
         * DB row id (todo/49) — only when the peer negotiated the capability;
         * otherwise the trailing field is not part of the agreed dialect and
         * the message keeps its legacy wire form. getConnection() only takes
         * its own leaf conn_lock, so holding client_lock here is safe. */
        auto command_conn = this->getConnection();
        if (command_conn != nullptr &&
            (command_conn->getNegotiatedFeatureFlags() & fss::transport::FSS_FEATURE_SERVER_COMMAND_ID) != 0)
        {
            msg->setServerCommandId(dbid);
        }
        /* Claim the resend window now, atomically with the check above, not
         * after the send returns: the recv thread can also call sendCommand()
         * directly (identify handling) while this outbound-worker call is
         * still mid-flight in the blocking send below, and without an
         * immediate claim both calls would see the stale (pre-send)
         * last_command_dbid/ts and dispatch the same command twice. Rolled
         * back on send failure, below, so a transient failure still retries
         * on the very next tick rather than waiting out the resend window. */
        prev_send_ts = this->last_command_send_ts;
        prev_dbid = this->last_command_dbid;
        this->last_command_send_ts = ts;
        this->last_command_dbid = dbid;
    } // client_lock released before the blocking send

    /* todo/92: command_delivery_lock is NOT held across the send below, so a
     * stalled write cannot wedge the recv thread that handles acks. Instead
     * the send is registered as in flight: an ack that arrives before the
     * mapping is published is parked, and settled once it is. */
    {
        std::scoped_lock delivery_guard(this->command_delivery_lock);
        ++this->commands_in_flight;
    }

    /* Null-safe base-class sendMsg: sendCommand() is called from the identify
     * path, which can lose its connection to a concurrent evict_oldest
     * teardown (see the pinned-connection note in processMessage); a cleared
     * connection reads as a failed send, taking the retry branch below. */
    if (!this->sendMsg(msg))
    {
        {
            std::scoped_lock delivery_guard(this->command_delivery_lock);
            --this->commands_in_flight;
            this->discardEarlyAcksIfIdle();
        }
        /* The socket write failed, so the command never reached the aircraft.
         * Undo the claim above so the command is retried on the next send tick
         * rather than appearing in the DB as dispatched — but only if nobody
         * else has since claimed a newer command; otherwise leave their claim
         * alone. A genuinely dead connection is reaped separately by the recv
         * thread's closed-message path. */
        {
            std::scoped_lock guard(this->client_lock);
            if (this->last_command_dbid == dbid && this->last_command_send_ts == ts)
            {
                this->last_command_dbid = prev_dbid;
                this->last_command_send_ts = prev_send_ts;
            }
        }
        FSS_LOG_WARN("server",
                     "Failed to send command dbid=" << dbid << " to " << client_name << "; will retry on next tick");
        return;
    }
    /* sendMsg stamped the per-connection message id into msg. Remember locally
     * which command row that id delivered, so an ack echoing it as
     * acked_command_id resolves to this exact row (todo/68) rather than being
     * reconstructed from (asset_id, dispatch_id) in SQL. Every delivery is
     * remembered, including a resend — the aircraft acks whichever frame it
     * actually received. */
    std::scoped_lock delivery_guard(this->command_delivery_lock);
    --this->commands_in_flight;
    if (this->recordDispatchedCommand(msg->getId(), dbid))
    {
        /* First delivery of this command on this connection, so record the
         * dispatch against the row (cached_asset_id is non-zero here — the
         * early return above guarantees it).
         *
         * A resend deliberately does NOT write (todo/68). The write is not
         * free: db_command_set_dispatch_id also clears ack_state,
         * ack_timestamp and ack_superseded_by to reopen the ack cycle, so
         * firing it every resend destroyed and rewrote the row's stored
         * outcome every 10 s for as long as the aircraft stayed connected —
         * the audit state the todo/45 fail-safe exists to protect, erased on
         * the healthy path, at a steady cost in non-evictable queue slots.
         * Nothing needs the stored dispatch_id to track the latest frame now
         * that the ack is keyed on the row id; it records which delivery the
         * ack columns describe, and that is the first one until the aircraft
         * reconnects and a new session dispatches afresh. */
        this->writer->enqueue(command_dispatch_write{dbid, msg->getId()});
    }
    /* Acks that raced the publication above. The dispatch write is already
     * queued, so these land after it, as they would have had the ack arrived
     * a moment later. */
    this->settleEarlyAcks();
    FSS_LOG_INFO("server", "dispatched command dbid=" << dbid << " to " << client_name);
}

auto fss::server::fss_client::applyCommandAck(fss::transport::fss_message_command_ack &ack_msg) -> bool
{
    /* Resolve the acked id against what this session actually dispatched
     * (todo/68). The wire id is only per-connection unique, so it names a row
     * only in combination with the session that sent it; translating here
     * means the write that reaches the database names one row outright, and an
     * ack for a dispatch this session never sent is dropped rather than being
     * turned into a plausible-looking update to somebody else's row. */
    uint64_t acked_dbid = this->lookupDispatchedCommand(ack_msg.getAckedCommandId());
    if (acked_dbid == 0)
    {
        return false;
    }
    this->writer->enqueue(command_ack_write{acked_dbid, static_cast<uint8_t>(ack_msg.getOutcome()),
                                            ack_msg.getTimeStamp(), static_cast<uint8_t>(ack_msg.getReason())});
    /* A terminal outcome ends the redelivery of that command on this
     * connection (todo/68). "received" is not terminal — it means the frame
     * arrived, not that the aircraft acted — so the resend must keep running
     * until it says what it did. Matches db_command_record_ack's writable set,
     * which treats NULL and received as unsettled. */
    if (ack_msg.getOutcome() != fss::transport::command_ack_received)
    {
        this->markCommandTerminallyAcked(acked_dbid);
    }
    return true;
}

void fss::server::fss_client::settleEarlyAcks()
{
    for (auto it = this->early_command_acks.begin(); it != this->early_command_acks.end();)
    {
        if (this->applyCommandAck(**it))
        {
            it = this->early_command_acks.erase(it);
        }
        else
        {
            ++it;
        }
    }
    this->discardEarlyAcksIfIdle();
}

void fss::server::fss_client::discardEarlyAcksIfIdle()
{
    if (this->commands_in_flight != 0 || this->early_command_acks.empty())
    {
        return;
    }
    /* Nothing is left that could publish a mapping for them. */
    for (const auto &ack : this->early_command_acks)
    {
        FSS_LOG_WARN("server", "Dropping command-ack for acked-command "
                                   << ack->getAckedCommandId() << " from " << this->getName()
                                   << ": no matching dispatch on this connection");
    }
    this->early_command_acks.clear();
}

auto fss::server::fss_client::recordDispatchedCommand(uint64_t dispatch_id, uint64_t command_dbid) -> bool
{
    std::scoped_lock guard(this->client_lock);
    this->dispatched_commands.emplace_back(dispatch_id, command_dbid);
    while (this->dispatched_commands.size() > max_tracked_dispatches)
    {
        this->dispatched_commands.pop_front();
    }
    /* Checked and claimed under the same lock as the insert above, for the
     * same reason sendCommand() claims its resend window before sending: the
     * recv thread's identify path and an outbound worker can both be in here
     * for the same command, and two dispatch writes for one delivery would
     * null the ack columns twice. */
    if (command_dbid == this->last_dispatch_write_dbid)
    {
        return false;
    }
    this->last_dispatch_write_dbid = command_dbid;
    return true;
}

void fss::server::fss_client::markCommandTerminallyAcked(uint64_t command_dbid)
{
    std::scoped_lock guard(this->client_lock);
    this->terminally_acked_dbid = command_dbid;
}

auto fss::server::fss_client::lookupDispatchedCommand(uint64_t dispatch_id) -> uint64_t
{
    std::scoped_lock guard(this->client_lock);
    /* Newest first: a resend of the same command adds a fresh entry, and the
     * aircraft is acking the delivery it most recently received. */
    auto entry =
        std::find_if(this->dispatched_commands.rbegin(), this->dispatched_commands.rend(),
                     [dispatch_id](const std::pair<uint64_t, uint64_t> &e) -> bool { return e.first == dispatch_id; });
    return entry == this->dispatched_commands.rend() ? 0 : entry->second;
}

void fss::server::fss_client::setClock(std::shared_ptr<fss::IClock> t_clock)
{
    if (t_clock == nullptr)
    {
        return;
    }
    this->clock = std::move(t_clock);
}

void fss::server::fss_client::setTimeoutMs(uint64_t ms)
{
    std::scoped_lock guard(this->client_lock);
    this->client_timeout_ms = ms;
}

void fss::server::fss_client::setIdentifyTimeoutMs(uint64_t ms)
{
    std::scoped_lock guard(this->client_lock);
    this->identify_timeout_ms = ms;
}

void fss::server::fss_client::setStalenessMs(uint64_t ms)
{
    std::scoped_lock guard(this->client_lock);
    this->position_staleness_ms = ms;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void fss::server::fss_client::setFeederRateLimits(uint64_t capacity, uint64_t refill_per_s)
{
    this->feeder_rate_capacity = capacity;
    this->feeder_rate_refill_per_s = refill_per_s;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

void fss::server::fss_client::setRateLimits(uint64_t capacity, uint64_t refill_per_s)
{
    this->msg_rate = rate_limiter(capacity, refill_per_s);
}

auto fss::server::fss_client::isTimedOut() -> bool
{
    std::scoped_lock guard(this->client_lock);
    if (!this->identified)
    {
        /* Only meaningful once the client has been activated: before that
         * activated_ms is unset, so a caller invoking isTimedOut() early must
         * not see a spurious timeout against an epoch-zero activation time. */
        if (!this->activated)
        {
            return false;
        }
        bool timed_out = (this->clock->now_ms() - this->activated_ms) > this->identify_timeout_ms;
        if (timed_out && !this->identify_timeout_logged)
        {
            this->identify_timeout_logged = true;
            FSS_LOG_WARN("server", "Client did not identify within deadline; pruning");
        }
        return timed_out;
    }
    if (!this->liveness_active)
    {
        return false;
    }
    return (this->clock->now_ms() - this->last_rtt_response_time) > this->client_timeout_ms;
}

void fss::server::fss_client::sendRTTRequest(const std::shared_ptr<fss::transport::fss_message_rtt_request> &rtt_req)
{
    /* todo/35: as in sendCommand(), client_lock must not be held across the
     * blocking send. Unlike sendCommand, the outstanding-request bookkeeping
     * must be keyed by the message id sendMsg() stamps onto rtt_req — and
     * that stamp only happens inside sendMsg() itself (fss_connection::
     * sendMsg, under its own send_lock, before the blocking write), so the
     * real id is not known until the call returns. The entry is therefore
     * pushed immediately after a successful send (todo/22: only a request
     * that actually went out is tracked), not before it.
     *
     * todo/53: the send below now goes through the null-safe base-class
     * sendMsg(), like sendCommand() and sendSMMSettings() — a connection
     * cleared by a concurrent teardown reads as a failed send (handled below
     * by reaping via clientDisconnected) instead of a null-pointer crash. */
    /* Sent on every tick, answered or not: the requests are what tells the
     * client that the server can still be heard, and on a lossy link a reply can
     * be seconds late (docs/decisions/93-lossy-link-tolerance.md). Deliberately
     * no timeout on an unanswered request here: isTimedOut() disconnects on
     * silence, which one late or dropped reply is not. */
    uint64_t now = this->clock->now_ms();
    if (!this->sendMsg(rtt_req))
    {
        /* The socket write failed, so the connection is broken. Reap the client
         * now rather than waiting out the liveness timeout against a peer that
         * can never answer (the recv thread's closed-message path would also get
         * here, but disconnecting directly is immediate and idempotent). */
        FSS_LOG_WARN("server", "Failed to send RTT request to " << this->getName() << "; disconnecting");
        this->client_handler->clientDisconnected(this);
        return;
    }
    uint64_t assigned_id = rtt_req->getId();
    std::shared_ptr<fss_client_rtt> stray;
    {
        std::scoped_lock guard(this->client_lock);
        auto found = std::find_if(
            this->stray_rtt_responses.begin(), this->stray_rtt_responses.end(),
            [assigned_id](const auto &candidate) -> bool { return candidate->getRequestId() == assigned_id; });
        if (found != this->stray_rtt_responses.end())
        {
            stray = *found;
        }
        if (stray != nullptr)
        {
            /* The response for this very request already arrived and was
             * recorded as unmatched (see the rtt_response handler) before this
             * function could push its own bookkeeping entry. Consume it now
             * instead of adding an outstanding entry that would never be
             * answered, and count it as hearing from the client. */
            this->stray_rtt_responses.remove(stray);
            this->last_rtt_response_time = this->clock->now_ms();
        }
        else
        {
            if (this->outstanding_rtt_requests.size() >= max_outstanding_rtt_requests)
            {
                this->outstanding_rtt_requests.pop_front();
            }
            this->outstanding_rtt_requests.push_back(std::make_shared<fss_client_rtt>(now, assigned_id));
        }
    }
    if (stray != nullptr)
    {
        uint64_t asset_id = this->cached_asset_id.load();
        if (asset_id != 0)
        {
            /* stray->getTimeStamp() is when the response was actually
             * received, which predates `now` (when this function resumed
             * after the send) — using it gives a truer round-trip duration
             * than clamping to `now` would. */
            uint64_t rtt_ms = stray->getTimeStamp() > now ? stray->getTimeStamp() - now : 0;
            this->writer->enqueue(rtt_write{asset_id, rtt_ms});
        }
    }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
void fss::server::fss_client::updateClockOffset(uint64_t client_timestamp, uint64_t rtt_ms, uint64_t recv_wall)
// NOLINTEND(bugprone-easily-swappable-parameters)
{
    /* 0 means the peer did not report its clock (or its clock genuinely reads
     * the epoch, which we deliberately treat the same — see the field comment
     * in fss-transport.hpp); either way there is nothing usable to fold in. */
    if (client_timestamp == 0)
    {
        return;
    }
    if (rtt_ms > max_rtt_for_clock_offset_ms)
    {
        return;
    }
    /* The request's midpoint in server wall-clock terms is half a round trip
     * before we received the response. rtt_ms is a duration, so subtracting it
     * from recv_wall is sound even though the RTT itself is timed on the
     * monotonic clock; the caller captures recv_wall adjacent to that monotonic
     * receive time so the two refer to the same instant. */
    int64_t midpoint = static_cast<int64_t>(recv_wall) - static_cast<int64_t>(rtt_ms / 2);
    int64_t sample = static_cast<int64_t>(client_timestamp) - midpoint;
    if (!this->clock_offset_measured)
    {
        this->client_clock_offset_ms = sample;
        this->clock_offset_measured = true;
    }
    else
    {
        /* EWMA in integer ms: once the estimate is within
         * clock_offset_smoothing_divisor-1 ms of a sample the delta truncates to
         * 0 and the value rests, which is far finer than any sane staleness
         * window — genuine drift larger than that floor is still tracked. */
        this->client_clock_offset_ms += (sample - this->client_clock_offset_ms) / clock_offset_smoothing_divisor;
    }
}

void fss::server::fss_client::logGpsFixState(bool t_fix_valid, bool t_have_coords)
{
    /* Aircraft only. The state machine below holds ONE fix state per
     * connection, which is only a truth when the connection carries one
     * aircraft's own GPS. A non-aircraft client does not: an fss-adsb feeder
     * relays reports for many arbitrary ICAO addresses down a single
     * connection (todo/28, e2e/test_adsb_forwarding.py), so a mixed stream
     * would flip the state between vehicles and log a loss/restore pair per
     * alternation — the throttle only holds while the state is UNCHANGED, so
     * the edges defeat it entirely — every line naming the feeder rather than
     * the vehicle the report describes.
     *
     * Guarded here rather than at the call site so the invariant lives with
     * the state it protects: the members are private to this class and this is
     * their only writer, so one guard covers any future caller instead of each
     * one having to restate it. The database write stays gated separately at
     * the call site (`aircraft && asset_id != 0`) — it needs the asset id too,
     * which the log line does not.
     *
     * No known feeder reaches the flip today, on either count: an older build
     * advertises 0, so flags_meaningful is false and fix_valid just tracks
     * have_coords; and per decision 76 fss-adsb always sets the coords-valid
     * bit, because it only builds a report once a message carried a position.
     * This guard is therefore defence for a relay that does forward an
     * estimate or a position-less vehicle, not a fix for an observed flood —
     * the defect being corrected is the scoping error itself, one fix state
     * asserted over many vehicles. */
    if (!this->aircraft)
    {
        return;
    }
    /* The row is written for every report; the log is for the human reading
     * stderr, so it names only the edges plus a periodic reminder. An aircraft
     * streams position at up to 5 Hz, so an unthrottled per-report line would
     * bury every other message in the log for the length of the outage. */
    if (this->gps_fix_state_known && this->gps_fix_valid == t_fix_valid)
    {
        if (!t_fix_valid)
        {
            uint64_t no_fix = ++this->no_fix_reports;
            if (no_fix % no_fix_log_interval == 0)
            {
                FSS_LOG_WARN("server",
                             "Client " << this->name << " still reporting no GPS fix (count=" << no_fix << ")");
            }
        }
        return;
    }
    const bool first = !this->gps_fix_state_known;
    this->gps_fix_state_known = true;
    this->gps_fix_valid = t_fix_valid;
    if (!t_fix_valid)
    {
        this->no_fix_reports = 1;
        FSS_LOG_WARN("server", "Position report with no GPS fix from "
                                   << this->name
                                   << (t_have_coords ? " (dead-reckoned estimate)" : " (no coordinates)"));
        return;
    }
    if (!first)
    {
        /* The restore edge was invisible before todo/76: the log said an
         * aircraft had lost its fix and then never mentioned it again. */
        FSS_LOG_INFO("server",
                     "GPS fix restored for " << this->name << " after " << this->no_fix_reports << " no-fix reports");
    }
    this->no_fix_reports = 0;
}

void fss::server::fss_client::refreshSmmSettings()
{
    uint64_t asset_id = this->cached_asset_id.load();
    if (asset_id == 0)
    {
        return;
    }
    auto smm = this->dbc->getSmmSettings(asset_id);
    /* nullopt is the read failing, not the asset having no settings: keep the
     * previous good cache rather than wiping an aircraft's settings over a
     * transient outage, the same discipline the server-list cache follows in
     * server.cpp (todo/69). An engaged null pointer still clears the cache --
     * that is a settings row genuinely gone. */
    if (!smm.has_value())
    {
        FSS_LOG_WARN("server", "SMM settings read failed for asset " << asset_id << "; keeping the cached settings");
        return;
    }
    std::scoped_lock guard(this->client_lock);
    this->cached_smm_settings = std::move(*smm);
}

void fss::server::fss_client::sendSMMSettings()
{
    std::shared_ptr<smm_settings> smm;
    {
        std::scoped_lock guard(this->client_lock);
        smm = this->cached_smm_settings;
    }
    if (smm != nullptr)
    {
        auto settings_msg = std::make_shared<fss::transport::fss_message_smm_settings>(
            smm->getAddress(), smm->getUsername(), smm->getPassword());
        /* Null-safe base-class sendMsg: also reached from the identify path,
         * same concurrent-teardown hazard as sendCommand(). */
        this->sendMsg(settings_msg);
    }
}

namespace {
/* nullptr when the DB read failed (partial/truncated result): the caller must
 * skip the send or keep its cached list rather than shipping a wrong one. A
 * genuinely empty active-server set is a non-null message with no servers. */
auto getServersListMsg(fss::server::IDatabase *dbc) -> std::shared_ptr<fss::transport::fss_message_server_list>
{
    auto servers = dbc->getActiveServers();
    if (!servers.has_value())
    {
        return nullptr;
    }
    auto server_list = std::make_shared<fss::transport::fss_message_server_list>();
    for (auto &server_details : *servers)
    {
        server_list->addServer(server_details.getAddress(), server_details.getPort());
    }
    return server_list;
}
} // namespace

void fss::server::fss_client::processMessage(std::shared_ptr<fss::transport::fss_message> msg)
{
    if (msg == nullptr)
    {
        return;
    }
#ifdef DEBUG
    std::cout << "Got message " << msg->getType() << std::endl;
#endif
    if (msg->getType() == fss::transport::message_type_closed)
    {
        if (this->identified)
        {
            FSS_LOG_INFO("server", (this->aircraft ? "Aircraft" : "Non-aircraft")
                                       << " client disconnected: " << this->getName());
        }
        this->client_handler->clientDisconnected(this);
        return;
    }
    /* Pin the connection for the remainder of this message (PR #332 TSan
     * crash): a concurrent teardown — e.g. duplicate_identity_evict_oldest
     * severing this client while its identify is still in flight — clears
     * the base class's pointer, and the only production protection is the
     * recv-thread join inside disconnect(), which callers off the recv
     * thread do not get. The local shared_ptr keeps the connection alive
     * and non-null for the whole call; after teardown its fd is closed, so
     * sends simply fail, exactly like any mid-message disconnect. */
    auto active_conn = this->getConnection();
    if (active_conn == nullptr || this->disconnect_requested.load())
    {
        return;
    }
    if (msg->getType() == fss::transport::message_type_version)
    {
        auto version_msg = std::dynamic_pointer_cast<fss::transport::fss_message_version>(msg);
        if (version_msg != nullptr)
        {
            if (this->version_received)
            {
                /* Duplicate handshake from a buggy peer. Honouring it would
                 * re-negotiate the protocol version mid-session and re-anchor
                 * the sequence check; instead advance the sequence (the
                 * duplicate still consumed a message id on the sender) and
                 * drop the message. This path runs before the rate limiter,
                 * so throttle the warning (first, then every 100th, with the
                 * running count) so a peer spamming version messages cannot
                 * flood the log. */
                ++this->duplicate_version_count;
                constexpr uint64_t log_every = 100;
                if (this->duplicate_version_count == 1 || (this->duplicate_version_count % log_every) == 0)
                {
                    FSS_LOG_WARN("server", "Ignoring duplicate protocol version message from "
                                               << this->getName() << " (seq=" << msg->getSeq()
                                               << ", count=" << this->duplicate_version_count << ")");
                }
                uint64_t wanted = this->expected_seq.load();
                if (wanted != 0 && msg->getSeq() == wanted)
                {
                    this->expected_seq.fetch_add(1);
                }
                return;
            }
            uint16_t peer_version = version_msg->getProtocolVersion();
            uint16_t peer_min = version_msg->getMinSupportedVersion();
            if (peer_version < fss::transport::FSS_PROTOCOL_MIN_VERSION ||
                peer_min > fss::transport::FSS_PROTOCOL_VERSION)
            {
                FSS_LOG_ERROR("server", "Client protocol version incompatible: peer="
                                            << peer_version << " peer_min=" << peer_min
                                            << " us=" << fss::transport::FSS_PROTOCOL_VERSION
                                            << " us_min=" << fss::transport::FSS_PROTOCOL_MIN_VERSION);
                this->client_handler->clientDisconnected(this);
                return;
            }
            uint16_t negotiated = std::min(peer_version, fss::transport::FSS_PROTOCOL_VERSION);
            active_conn->setNegotiatedVersion(negotiated);
            active_conn->setNegotiatedFeatureFlags(
                fss::transport::negotiateFeatureFlags(version_msg->getFeatureFlags()));
            this->version_received = true;
            if (negotiated >= 2)
            {
                this->expected_seq.store(msg->getId() + 1);
            }
            auto resp = std::make_shared<fss::transport::fss_message_version>();
            active_conn->sendMsg(resp);
        }
        return;
    }
    /* In-order / duplicate detection (v2+). Each peer numbers the messages it
     * sends with a monotonic per-connection counter; we require the next id to
     * match. This is an application-level integrity check that rejects
     * reordered or duplicated messages within a session — it is NOT a security
     * replay defence. Under its security assumptions TLS already provides
     * replay and reorder protection at the record layer, so this check is not
     * relied upon to stop an attacker. */
    if (active_conn->getNegotiatedVersion() >= 2)
    {
        uint64_t wanted = this->expected_seq.load();
        if (wanted != 0)
        {
            if (msg->getSeq() != wanted)
            {
                /* todo/39: under this check's own stated assumptions (TLS
                 * already rules out genuine reorder/replay at the record
                 * layer), a mismatch on a live connection means either a
                 * broken/misbehaving peer or a local framing bug (e.g. a
                 * consumed-but-never-sent id — see todo/38) — either way,
                 * expected_seq only advances on a match, so silently dropping
                 * would freeze every subsequent message (positions, status,
                 * RTT responses included) in a permanent drop loop until the
                 * 30s liveness timeout eventually reaps the connection.
                 * Disconnect immediately instead, exactly as the identity
                 * case already did — a loud failure and clean reconnect beats
                 * 30s of silently discarded telemetry. Only one such log line
                 * can ever fire per session now (the session ends here), so
                 * no throttling counter is needed. */
                FSS_LOG_WARN("server", "Out-of-order or duplicate message seq=" << msg->getSeq() << " expected="
                                                                                << wanted << " from " << this->getName()
                                                                                << "; disconnecting");
                this->client_handler->clientDisconnected(this);
                return;
            }
            this->expected_seq.fetch_add(1);
        }
    }
    if (!this->identified)
    {
        /* Legacy clients (pre-version-handshake) send identity directly.
         * Log once so the connection is visible, then fall through with
         * negotiated_version = LEGACY (0). */
        if (!this->version_received)
        {
            FSS_LOG_WARN("server", "Legacy client: no protocol version handshake (assuming version 0)");
            this->version_received = true;
        }
        if (msg->getType() == fss::transport::message_type_identity)
        {
            auto identity_msg = std::dynamic_pointer_cast<fss::transport::fss_message_identity>(msg);
            if (identity_msg != nullptr)
            {
                auto client_name = identity_msg->getName();
                auto possible_names = active_conn->getClientNames();
                bool name_valid = false;
                if (possible_names.empty())
                {
                    FSS_LOG_ERROR("server", "Rejecting client: no CN found in certificate");
                }
                else
                {
                    name_valid = std::any_of(possible_names.begin(), possible_names.end(),
                                             [&client_name](const auto &n) -> auto { return n == client_name; });
                }
                if (!name_valid)
                {
                    if (!possible_names.empty())
                    {
                        /* The empty-CN case logged above; this is the
                         * cert-present-but-name-differs case — a
                         * misconfigured client at best, an impersonation
                         * attempt at worst. Name both sides so the
                         * mismatch is diagnosable from this line alone. */
                        FSS_LOG_ERROR("server", "Rejecting identity '" << client_name
                                                                       << "': does not match certificate CN '"
                                                                       << possible_names.front() << "'");
                    }
                    this->client_handler->clientDisconnected(this);
                    return;
                }
                auto asset_id_opt = this->dbc->getAssetId(client_name);
                if (this->disconnect_requested.load())
                {
                    return;
                }
                if (!asset_id_opt.has_value())
                {
                    /* The lookup itself failed (DB read error) -- distinct
                     * from a genuinely unknown asset below (todo/60), so a
                     * read outage reads as a DB incident, not a fleet of bad
                     * CNs. A client whose identify lands here will redial and
                     * be rejected again on every reconnect tick until the
                     * outage clears. */
                    FSS_LOG_ERROR("server",
                                  "Rejecting identity '" << client_name << "': asset lookup failed (DB read error)");
                    this->client_handler->clientDisconnected(this);
                    return;
                }
                uint64_t asset_id = *asset_id_opt;
                if (asset_id == 0)
                {
                    /* The query ran fine and found no asset by this name --
                     * an unregistered/misconfigured client, not a DB
                     * problem. Recurs at reconnect-backoff cadence, which is
                     * the visibility we want for this case. */
                    FSS_LOG_WARN("server",
                                 "Rejecting identity '" << client_name << "': no matching asset in the database");
                    this->client_handler->clientDisconnected(this);
                    return;
                }
                /* todo/31: apply the configured duplicate-identity policy
                 * before this session is marked identified, so a rejected
                 * newcomer never gets far enough to receive commands or
                 * have its telemetry stored against the shared asset_id.
                 * The handler reserves asset_id for this client atomically
                 * with the check (todo/44); the store below publishes the
                 * id for the poller and telemetry paths. */
                if (!this->client_handler->resolveDuplicateIdentity(this, asset_id))
                {
                    FSS_LOG_WARN("server", "Rejecting duplicate identity for asset_id "
                                               << asset_id << " (" << client_name
                                               << "): an existing session is already live");
                    this->client_handler->clientDisconnected(this);
                    return;
                }
                this->cached_asset_id.store(asset_id);
                /* nullopt is the read failing, not the asset having nothing
                 * pending: leave pending_command alone and let the 100 ms
                 * poller pick the command up, rather than recording "no
                 * command waiting" on the strength of a failed read
                 * (todo/69). */
                if (auto pending = this->dbc->getCommand(asset_id))
                {
                    this->setPendingCommand(*pending);
                }
                else
                {
                    FSS_LOG_WARN("server", "Pending-command read failed during identify of asset_id "
                                               << asset_id << "; the command poller will retry");
                }
                {
                    std::scoped_lock guard(this->client_lock);
                    this->name = std::move(client_name);
                    this->liveness_active = true;
                    this->last_rtt_response_time = this->clock->now_ms();
                }
                this->aircraft = true;
                this->identified = true;
                FSS_LOG_INFO("server", "Aircraft client identified: " << this->getName());
                this->sendCommand();
                /* Identify runs on the recv thread, where a synchronous DB
                 * read is allowed — prime the cache so the settings go out
                 * now rather than after the poller's next refresh. */
                this->refreshSmmSettings();
                this->sendSMMSettings();
                /* A failed read (nullptr) skips the send; the client gets
                 * the list from the poller's 15 s broadcast instead. */
                if (auto server_list_msg = getServersListMsg(this->dbc))
                {
                    active_conn->sendMsg(server_list_msg);
                }
                else
                {
                    FSS_LOG_WARN("server", "Server-list read failed during identify of "
                                               << this->getName() << "; relying on the periodic broadcast");
                }
            }
        }
        else if (msg->getType() == fss::transport::message_type_identity_non_aircraft)
        {
            auto possible_names = active_conn->getClientNames();
            if (possible_names.empty())
            {
                FSS_LOG_ERROR("server", "Rejecting non-aircraft client: no CN found in certificate");
                this->client_handler->clientDisconnected(this);
                return;
            }
            const auto &client_name = possible_names.front();
            /* One query answers unknown / active aircraft / retired aircraft.
             * getAssetId alone reports a retired aircraft as 0, the same as a
             * name nobody registered, which would admit its still-valid
             * certificate as a feeder and relay its positions to other
             * aircraft (todo/85); and a second read for retirement could
             * straddle a retire/reactivate and reach the same result. */
            auto state_opt = this->dbc->getAssetNameState(client_name);
            if (this->disconnect_requested.load())
            {
                return;
            }
            if (!state_opt.has_value())
            {
                /* Can't prove this CN isn't an aircraft's -- treat the read
                 * failure the same as the aircraft branch above (todo/60),
                 * not as "belongs to a known aircraft". */
                FSS_LOG_ERROR("server", "Rejecting non-aircraft client: asset lookup failed for CN "
                                            << client_name << " (DB read error)");
                this->client_handler->clientDisconnected(this);
                return;
            }
            if (*state_opt == fss::server::IDatabase::asset_name_state::active)
            {
                FSS_LOG_ERROR("server",
                              "Rejecting non-aircraft client: CN " << client_name << " belongs to a known aircraft");
                this->client_handler->clientDisconnected(this);
                return;
            }
            if (*state_opt == fss::server::IDatabase::asset_name_state::retired)
            {
                FSS_LOG_ERROR("server",
                              "Rejecting non-aircraft client: CN " << client_name << " belongs to a retired aircraft");
                this->client_handler->clientDisconnected(this);
                return;
            }
            {
                std::scoped_lock guard(this->client_lock);
                this->name = client_name;
                /* Enable liveness tracking so a dead non-aircraft client is
                 * reaped on RTT timeout, the same as an aircraft. RTT requests
                 * already go to every client and responses update
                 * last_rtt_response_time regardless of type. */
                this->liveness_active = true;
                this->last_rtt_response_time = this->clock->now_ms();
            }
            this->aircraft = false;
            this->identified = true;
            /* todo/97: a feeder is sized for many aircraft, not one. Swapped on
             * the recv thread, the only thread that touches msg_rate. */
            this->msg_rate = rate_limiter(this->feeder_rate_capacity, this->feeder_rate_refill_per_s);
            FSS_LOG_INFO("server", "Non-aircraft client identified: " << client_name);
            /* todo/87: the one thing a non-aircraft session is otherwise never
             * sent, so its library has no way to tell an admitted session from
             * a TLS-only or refused one. Only to peers that negotiated it; an
             * older client would not know the type. */
            if ((active_conn->getNegotiatedFeatureFlags() & fss::transport::FSS_FEATURE_IDENTITY_ACCEPTED) != 0)
            {
                active_conn->sendMsg(std::make_shared<fss::transport::fss_message_identity_accepted>());
            }
        }
        else
        {
            this->sendMsg(std::make_shared<fss::transport::fss_message_identity_required>());
        }
    }
    else
    {
        /* todo/37: rtt_response must never be rate-limited alongside bulk
         * telemetry — a dropped response makes a live, healthy connection
         * look timed out, since isTimedOut() only advances on a matched
         * response. It is exempted outright rather than given its own bucket:
         * an unmatched response only ever does bounded work (outstanding_rtt_
         * requests and stray_rtt_responses are both small and hard-capped),
         * so there is no flood vector to size a bucket against.
         *
         * command_ack gets its own small bucket instead of a blanket
         * exemption. A dropped ack is a permanent loss of the command/ack
         * audit link (the FMU sends one exactly once and never resends), but
         * unlike rtt_response an ack is *not* naturally bounded: nothing
         * in-session validates it against a command this server actually
         * dispatched before enqueueing, and command_ack_write is a protected
         * task in the shared db_write_queue that can evict other assets'
         * telemetry and even other command writes under sustained pressure
         * (todo/20). Fully exempting it would let one identified peer flood
         * that queue at line rate. The dedicated bucket is sized well above
         * any legitimate cadence (a command produces at most two acks) while
         * still capping a flood far below "unbounded". */
        bool exempt_from_rate_limit = msg->getType() == fss::transport::message_type_rtt_response;
        bool is_command_ack = msg->getType() == fss::transport::message_type_command_ack;
        bool rate_ok = exempt_from_rate_limit || (is_command_ack ? this->command_ack_rate.consume(this->clock->now_ms())
                                                                 : this->msg_rate.consume(this->clock->now_ms()));
        if (!rate_ok)
        {
            auto now_ms = this->clock->now_ms();
            if (is_command_ack)
            {
                /* Distinct counters/log from telemetry drops (todo/37 item
                 * 3): a lost ack must never look like an ordinary telemetry
                 * drop in the logs. */
                ++this->ack_rate_limit_rejects;
                FSS_LOG_DEBUG("server", "Rate-limiting command_ack from "
                                            << this->name << " (rejects=" << this->ack_rate_limit_rejects << ")");
                if (this->last_ack_rate_limit_log_ms == 0)
                {
                    this->last_ack_rate_limit_log_ms = now_ms;
                }
                else if (now_ms - this->last_ack_rate_limit_log_ms >= 1000)
                {
                    FSS_LOG_WARN("server", "Rate-limiting command_ack from "
                                               << this->name << " - dropped " << this->ack_rate_limit_rejects
                                               << " acks in the last " << (now_ms - this->last_ack_rate_limit_log_ms)
                                               << "ms");
                    this->ack_rate_limit_rejects = 0;
                    this->last_ack_rate_limit_log_ms = now_ms;
                }
                return;
            }
            ++this->rate_limit_rejects;
            this->rate_limit_dropped.fetch_add(1);
            FSS_LOG_DEBUG("server",
                          "Rate-limiting client " << this->name << " (rejects=" << this->rate_limit_rejects << ")");
            if (this->last_rate_limit_log_ms == 0)
            {
                this->last_rate_limit_log_ms = now_ms;
            }
            else if (now_ms - this->last_rate_limit_log_ms >= 1000)
            {
                FSS_LOG_WARN("server", "Rate-limiting client " << this->name << " - dropped "
                                                               << this->rate_limit_rejects << " messages in the last "
                                                               << (now_ms - this->last_rate_limit_log_ms) << "ms");
                this->rate_limit_rejects = 0;
                this->last_rate_limit_log_ms = now_ms;
            }
            return;
        }
        uint64_t asset_id = this->cached_asset_id.load();
        switch (msg->getType())
        {
            case fss::transport::message_type_unknown:
            case fss::transport::message_type_closed:
            case fss::transport::message_type_identity:
            case fss::transport::message_type_identity_non_aircraft:
            case fss::transport::message_type_identity_required:
            case fss::transport::message_type_identity_accepted:
            case fss::transport::message_type_version: break;
            case fss::transport::message_type_rtt_request: {
                /* todo/92: reply from the outbound worker; an inline send here
                 * would park the recv thread behind a stalled outbound write. */
                this->queueRTTReply(msg->getId());
            }
            break;
            case fss::transport::message_type_rtt_response: {
                std::shared_ptr<fss_client_rtt> rtt_req = nullptr;
                uint64_t current_ts = this->clock->now_ms();
                /* Captured adjacent to the monotonic receive time above so the
                 * wall and monotonic readings refer to the same instant (see
                 * updateClockOffset). */
                uint64_t recv_wall = fss::fss_current_timestamp();
                auto rtt_resp_msg = std::dynamic_pointer_cast<fss::transport::fss_message_rtt_response>(msg);
                if (rtt_resp_msg != nullptr)
                {
                    std::scoped_lock guard(this->client_lock);
                    auto &outstanding = this->outstanding_rtt_requests;
                    auto answered =
                        std::find_if(outstanding.begin(), outstanding.end(), [&rtt_resp_msg](const auto &req) -> bool {
                            return req->getRequestId() == rtt_resp_msg->getRequestId();
                        });
                    if (answered != outstanding.end())
                    {
                        rtt_req = *answered;
                        /* Forget the earlier requests too: replies come in
                         * order, so theirs were dropped by the client's bounded
                         * outbound queue and are never coming. */
                        outstanding.erase(outstanding.begin(), std::next(answered));
                        this->last_rtt_response_time = this->clock->now_ms();
                    }
                    else
                    {
                        /* todo/35: sendRTTRequest() cannot push its bookkeeping
                         * entry until sendMsg() returns (the id is only stamped
                         * onto the message inside that call), so an
                         * exceptionally fast response can arrive here first and
                         * find no match. Remember it, bounded, so
                         * sendRTTRequest() can reconcile it and still count it as
                         * hearing from the client. */
                        if (this->stray_rtt_responses.size() >= max_stray_rtt_responses)
                        {
                            this->stray_rtt_responses.pop_front();
                        }
                        this->stray_rtt_responses.push_back(
                            std::make_shared<fss_client_rtt>(current_ts, rtt_resp_msg->getRequestId()));
                    }
                }
                if (rtt_req != nullptr)
                {
                    uint64_t rtt_ms = current_ts - rtt_req->getTimeStamp();
                    if (asset_id != 0)
                    {
#ifdef DEBUG
                        std::cout << "RTT for " << this->getName() << " is " << rtt_ms << std::endl;
#endif
                        this->writer->enqueue(rtt_write{asset_id, rtt_ms});
                    }
                    /* RTT clock-offset (todo/17 item 3): only when the peer
                     * negotiated the capability — otherwise any trailing
                     * timestamp is not part of the agreed dialect and is ignored. */
                    if ((active_conn->getNegotiatedFeatureFlags() & fss::transport::FSS_FEATURE_RTT_OFFSET) != 0)
                    {
                        this->updateClockOffset(rtt_resp_msg->getClientTimestamp(), rtt_ms, recv_wall);
                    }
                }
            }
            break;
            case fss::transport::message_type_position_report: {
                uint64_t report_ts = msg->getTimeStamp();
                if (this->position_staleness_ms != 0 && report_ts > 0)
                {
                    uint64_t now = fss::fss_current_timestamp();
                    /* Compare the client-stamped time against the server clock,
                     * offset-corrected (client_clock_offset_ms is measured from
                     * RTT responses that carry the client's clock, else 0). The
                     * window is symmetric: a clock ahead of the server is as
                     * wrong as one behind, so future-dated reports are rejected
                     * too.
                     *
                     * Take the signed difference from the unsigned subtraction so
                     * the two epoch-ms values are never narrowed to int64 (the
                     * difference itself is small and always fits). */
                    int64_t diff = now >= report_ts ? static_cast<int64_t>(now - report_ts)
                                                    : -static_cast<int64_t>(report_ts - now);
                    int64_t skew = diff + this->client_clock_offset_ms;
                    int64_t magnitude = skew < 0 ? -skew : skew;
                    if (magnitude > static_cast<int64_t>(this->position_staleness_ms))
                    {
                        uint64_t discards = ++this->staleness_discards;
                        this->staleness_discarded_total.fetch_add(1);
                        const uint64_t log_now_ms = this->clock->now_ms();
                        const bool repeat_due =
                            discards > 1 && log_now_ms - this->last_staleness_log_ms >= staleness_repeat_log_ms;
                        if (discards == 1 || discards == staleness_escalation_threshold ||
                            discards % staleness_escalation_interval == 0 || repeat_due)
                        {
                            this->last_staleness_log_ms = log_now_ms;
                        }
                        if (discards == 1)
                        {
                            FSS_LOG_WARN("server", "Stale position report from " << this->name << " (skew=" << skew
                                                                                 << "ms), discarding");
                        }
                        else if (discards == staleness_escalation_threshold ||
                                 discards % staleness_escalation_interval == 0 || repeat_due)
                        {
                            FSS_LOG_ERROR("server", "Client " << this->name << " clock skew suspected (skew=" << skew
                                                              << "ms, " << discards
                                                              << " consecutive), discarding all positions");
                        }
                        return;
                    }
                    /* In-window: the clock is fine, so clear the skew streak
                     * even if the coordinate below is later rejected. */
                    if (this->staleness_discards >= staleness_escalation_threshold)
                    {
                        FSS_LOG_INFO("server", "Client "
                                                   << this->name
                                                   << " position reports are within the staleness window again after "
                                                   << this->staleness_discards << " consecutive discards");
                    }
                    this->staleness_discards = 0;
                }
                /* NaN coordinates are the wire sentinel for "no GPS fix" (see
                 * pack_scaled_coord): the report carries no position at all. */
                const bool have_coords = !std::isnan(msg->getLatitude()) && !std::isnan(msg->getLongitude());
                if (have_coords && !is_valid_coordinate(msg->getLatitude(), msg->getLongitude()))
                {
                    /* Out of range or infinite: a malformed report, not a fix
                     * report. It says nothing about the GPS, so it is discarded
                     * outright and leaves no record. */
                    FSS_LOG_WARN("server", "Invalid position report coordinates (lat=" << msg->getLatitude()
                                                                                       << " lon=" << msg->getLongitude()
                                                                                       << "), discarding");
                    return;
                }
                /* The flags word's coords-valid bit is only meaningful from a
                 * peer that negotiated the capability: one that predates it
                 * leaves the word at 0, and reading that as "no fix" would mark
                 * every report it ever sends as dead-reckoned. Without coords
                 * there is nothing for a fix to back, so the bit cannot make
                 * such a report valid. */
                auto pos_msg = std::dynamic_pointer_cast<fss::transport::fss_message_position_report>(msg);
                const bool flags_meaningful = pos_msg != nullptr && (active_conn->getNegotiatedFeatureFlags() &
                                                                     fss::transport::FSS_FEATURE_POSITION_FLAGS) != 0;
                const bool fix_valid =
                    have_coords &&
                    (!flags_meaningful || (pos_msg->getFlags() & fss::transport::FSS_POSITION_FLAG_VALID_COORDS) != 0);
                this->logGpsFixState(fix_valid, have_coords);
                if (this->aircraft && asset_id != 0)
                {
                    /* Recorded whether or not there is a fix, carrying the
                     * validity with it (todo/76). An aircraft reporting itself
                     * blind is exactly what the operator cannot otherwise see:
                     * a position that stops advancing looks identical to a
                     * dropout, and RTT keeps the asset marked connected
                     * throughout. */
                    this->writer->enqueue(position_write{asset_id, msg->getLatitude(), msg->getLongitude(),
                                                         msg->getAltitude(), fix_valid});
                }
                if (have_coords)
                {
                    /* A NaN coordinate is never relayed: to a receiving
                     * aircraft it is a hazard, not information. A dead-reckoned
                     * coordinate is relayed unchanged, flags word included, so
                     * the receiver applies its own policy to it. */
                    this->client_handler->broadcastMsg(msg, this);
                }
            }
            break;
            case fss::transport::message_type_system_status: {
                auto status_msg = std::dynamic_pointer_cast<fss::transport::fss_message_system_status>(msg);
                if (status_msg != nullptr && asset_id != 0)
                {
                    this->writer->enqueue(status_write{asset_id, status_msg->getBatRemaining(),
                                                       status_msg->getBatMAHUsed(), status_msg->getBatVoltage()});
                }
            }
            break;
            case fss::transport::message_type_search_status: {
                auto status_msg = std::dynamic_pointer_cast<fss::transport::fss_message_search_status>(msg);
                if (status_msg != nullptr && asset_id != 0)
                {
                    this->writer->enqueue(search_status_write{asset_id, status_msg->getSearchId(),
                                                              status_msg->getSearchCompleted(),
                                                              status_msg->getSearchTotal()});
                }
            }
            break;
            case fss::transport::message_type_command_ack: {
                /* An aircraft client acking a command we sent (todo/17 item 1).
                 * Only honour it when the peer negotiated the capability — a
                 * conforming client never sends one otherwise, so an ack without
                 * the flag is from a misbehaving/forged peer and is dropped. */
                if ((active_conn->getNegotiatedFeatureFlags() & fss::transport::FSS_FEATURE_COMMAND_ACK) == 0)
                {
                    break;
                }
                /* A reply can arrive before sendMsg returns (todo/92: the lock
                 * is only held for the short publish steps, not the write). */
                std::scoped_lock delivery_guard(this->command_delivery_lock);
                auto ack_msg = std::dynamic_pointer_cast<fss::transport::fss_message_command_ack>(msg);
                if (ack_msg != nullptr && !this->applyCommandAck(*ack_msg))
                {
                    if (this->commands_in_flight != 0)
                    {
                        /* The send that this ack answers may not have
                         * published its mapping yet; sendCommand() settles it. */
                        if (this->early_command_acks.size() >= max_early_command_acks)
                        {
                            this->early_command_acks.pop_front();
                        }
                        this->early_command_acks.push_back(std::move(ack_msg));
                    }
                    else
                    {
                        /* Either the connection has no identified asset (so it
                         * can never have been sent a command), or the id does
                         * not match any dispatch this session made. A
                         * conforming client only acks a command it was just
                         * sent, so log it rather than letting it vanish. */
                        FSS_LOG_WARN("server", "Dropping command-ack for acked-command "
                                                   << ack_msg->getAckedCommandId() << " from " << this->name
                                                   << ": no matching dispatch on this connection");
                    }
                }
            }
            break;
            case fss::transport::message_type_command:
            case fss::transport::message_type_server_list:
            case fss::transport::message_type_smm_settings: break;
        }
    }
}

namespace flight_safety_system::server {
/* Exposed so server.cpp can broadcast the server list without duplicating
 * the helper. Not in the public header — only the server binary uses it.
 * nullptr when the DB read failed: the poller must keep the previous cached
 * list rather than replacing it (todo/24). */
auto build_server_list_msg(IDatabase *dbc) -> std::shared_ptr<transport::fss_message_server_list>
{
    return getServersListMsg(dbc);
}
} // namespace flight_safety_system::server
