// Copyright (c) MongoDB, Inc.
// SPDX-License-Identifier: SSPL-1.0

#pragma once

#include "mongo/base/status.h"
#include "mongo/base/status_with.h"
#include "mongo/db/auth/user_name.h"
#include "mongo/db/client.h"
#include "mongo/db/namespace_string.h"
#include "mongo/db/operation_context.h"
#include "mongo/db/pipeline/process_interface/mongo_process_interface.h"
#include "mongo/db/query/client_cursor/cursor_id.h"
#include "mongo/db/query/client_cursor/generic_cursor.h"
#include "mongo/db/query/client_cursor/generic_cursor_gen.h"
#include "mongo/db/query/query_stats/key.h"
#include "mongo/db/service_context.h"
#include "mongo/db/session/kill_sessions.h"
#include "mongo/db/session/logical_session_id.h"
#include "mongo/db/session/logical_session_id_gen.h"
#include "mongo/db/session/session_killer.h"
#include "mongo/platform/atomic.h"
#include "mongo/platform/random.h"
#include "mongo/s/query/exec/cluster_client_cursor.h"
#include "mongo/s/query/exec/cluster_client_cursor_guard.h"
#include "mongo/s/query/exec/cluster_client_cursor_params.h"
#include "mongo/stdx/unordered_map.h"
#include "mongo/stdx/unordered_set.h"
#include "mongo/util/assert_util.h"
#include "mongo/util/clock_source.h"
#include "mongo/util/concurrency/with_lock.h"
#include "mongo/util/modules.h"
#include "mongo/util/time_support.h"
#include "mongo/util/uuid.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include <vector>

#include <boost/move/utility_core.hpp>
#include <boost/optional/optional.hpp>

namespace [[MONGO_MOD_PUBLIC]] mongo {

class ClockSource;
class OperationContext;
template <typename T>
class StatusWith;

// 'CursorsAuthzCheckFnInputType' represents the argument of a the 'CursorsAuthzCheckFn' function.
// The function may be passed into a ClusterCursorManager method which checks whether the
// current client is authorized to perform the operation in question by checking the user that
// issues the command against the authorised users.
using AuthzCheckFnInputType = const boost::optional<UserName>&;
using AuthzCheckFn = std::function<Status(AuthzCheckFnInputType)>;

// 'ReleaseMemoryAuthzCheckFnInputType' represents the argument of a the 'ReleaseMemoryAuthzCheckFn'
// function. The function may be passed into a ClusterCursorManager method which checks whether
// the current client is authorized to perform the operation in question by checking whether the
// user has privileges over a namespace.
using ReleaseMemoryAuthzCheckFnInputType = const NamespaceString&;
using ReleaseMemoryAuthzCheckFn = std::function<Status(ReleaseMemoryAuthzCheckFnInputType)>;

// 'KillCursorAuthzCheckFnInput' carries both the cursor's stored namespace and its authenticated
// owner — the two fields required by auth::checkAuthForKillCursors.  Using a dedicated input type
// (rather than the user-only AuthzCheckFn) ensures the auth check is evaluated against the
// cursor's actual namespace, not the client-supplied request namespace.
struct KillCursorAuthzCheckFnInput {
    const NamespaceString& nss;
    const boost::optional<UserName>& userName;
};
using KillCursorAuthzCheckFnInputType = const KillCursorAuthzCheckFnInput&;
using KillCursorAuthzCheckFn = std::function<Status(KillCursorAuthzCheckFnInputType)>;

/**
 * ClusterCursorManager is a container for ClusterClientCursor objects.  It manages the lifetime of
 * its registered cursors and tracks basic information about them.
 *
 * Each registered cursor is either in a 'pinned' or an 'idle' state.  Registered cursors must be
 * pinned in order to iterate results, and cursors may only be pinned by one client at a time (this
 * ensures that the result stream is only directed to a single client at a time).  Pinning a cursor
 * transfers ownership of the cursor to a PinnedCursor object (although the manager maintains
 * information about registered cursors even when they're pinned).  Ownership is transferred back to
 * the manager by calling PinnedCursor::returnCursor().
 *
 * The manager supports killing of registered cursors, either through the PinnedCursor object or
 * with the kill*() suite of methods.
 *
 * No public methods throw exceptions, and all public methods are thread-safe.
 */
class ClusterCursorManager {
    ClusterCursorManager(const ClusterCursorManager&) = delete;
    ClusterCursorManager& operator=(const ClusterCursorManager&) = delete;

public:
    //
    // Enum/struct declarations, for use with public methods below.
    //

    enum class CursorType {
        // Represents a cursor retrieving data from a single remote source.
        SingleTarget,

        // Represents a cursor retrieving data from multiple remote sources.
        MultiTarget,

        // Represents a cursor retrieving data queued in memory on the router.
        QueuedData,
    };

    enum class CursorLifetime {
        // Represents a cursor that should be killed automatically after a period of inactivity.
        Mortal,

        // Represents a "no timeout" cursor.
        Immortal,
    };

    enum class CursorState {
        // Represents a non-exhausted cursor.
        NotExhausted,

        // Represents an exhausted cursor.
        Exhausted,
    };

    /** Count of open cursors, by type. */
    struct OpenCursorStats {
        size_t multiTarget;
        size_t singleTarget;
        size_t queuedData;
        size_t pinned;
    };

    /**
     * PinnedCursor is a moveable, non-copyable class representing ownership of a cursor that has
     * been leased from a ClusterCursorManager.
     *
     * A PinnedCursor can either be in a state where it owns a cursor, or can be in a null state
     * where it owns no cursor.  If a cursor is owned, the underlying cursor can be iterated with
     * next(), and the underlying cursor can be returned to the manager with the returnCursor()
     * method (and after it is returned, no cursor will be owned). When a PinnedCursor is created,
     * the underlying cursor is attached to the current OperationContext.
     *
     * Invoking the PinnedCursor's destructor while it owns a cursor will kill, detach from the
     * current OperationContext, and return the cursor.
     */
    class PinnedCursor {
        PinnedCursor(const PinnedCursor&) = delete;
        PinnedCursor& operator=(const PinnedCursor&) = delete;

    public:
        /**
         * Creates a PinnedCursor owning no cursor.
         */
        PinnedCursor() = default;

        /**
         * If a cursor is not owned, performs no action.  Otherwise, informs the manager that the
         * cursor should be killed, and transfers ownership of the cursor back to the manager.
         */
        ~PinnedCursor();

        /**
         * Creates a PinnedCursor by moving from 'other'.
         */
        PinnedCursor(PinnedCursor&& other);

        /**
         * Moves 'other' into '*this'.  If '*this' was owning a cursor, informs the manager that the
         * cursor should be killed, and transfers ownership of the cursor back to the manager.
         */
        PinnedCursor& operator=(PinnedCursor&& other);

        /**
         * Returns a pointer to the ClusterClientCursor that this PinnedCursor owns. A cursor must
         * be owned.
         */
        ClusterClientCursor* operator->() const {
            tassert(11052333, "Expected PinnedCursor to own a cursor", _cursor);
            return _cursor.get();
        }

        /**
         * Returns a pointer to the ClusterClientCursor that this PinnedCursor owns. A cursor must
         * be owned.
         */
        ClusterClientCursor* get() const {
            tassert(11052334, "Expected PinnedCursor to own a cursor", _cursor);
            return _cursor.get();
        }

        /**
         * Transfers ownership of the underlying cursor back to the manager, and detaches it from
         * the current OperationContext. A cursor must be owned, and a cursor will no longer be
         * owned after this method completes.
         *
         * If 'Exhausted' is passed, the manager will de-register and destroy the cursor after it
         * is returned, or when a concurrent failed rebuild marked it for removal on return.
         *
         * Returns true if the cursor was destroyed by this call, false if it remains registered.
         */
        bool returnCursor(CursorState cursorState);

        /**
         * Drops the underlying cursor but leaves its entry registered and in-use, so a concurrent
         * killCursors or getMore finds it in-use rather than as CursorNotFound. A later
         * registration that reuses the same id overwrites the entry; afterwards the PinnedCursor
         * owns no cursor.
         */
        void detachCursorKeepingEntry();

        /**
         * Returns the cursor id for the underlying cursor, or zero if no cursor is owned.
         */
        CursorId getCursorId() const;

        /**
         * Returns a GenericCursor version of the pinned cursor.
         */
        GenericCursor toGenericCursor() const;

    private:
        // ClusterCursorManager is a friend so that its methods can call the PinnedCursor
        // constructor declared below, which is private to prevent clients from calling it directly.
        friend class ClusterCursorManager;

        /**
         * Creates a PinnedCursor owning the given cursor, which must be checked out from the given
         * manager.  Does not take ownership of 'manager'.  'manager' and 'cursor' must be non-null,
         * and 'cursorId' must be non-zero.
         */
        PinnedCursor(ClusterCursorManager* manager,
                     ClusterClientCursorGuard&& cursor,
                     const NamespaceString& nss,
                     CursorId cursorId);

        /**
         * Informs the manager that the cursor should be killed, and transfers ownership of the
         * cursor back to the manager.  A cursor must be owned.
         */
        void returnAndKillCursor();

        ClusterCursorManager* _manager = nullptr;
        std::unique_ptr<ClusterClientCursor> _cursor;
        NamespaceString _nss;
        CursorId _cursorId = 0;
    };

    /**
     * CursorEntry is a movable, non-copyable container for a single cursor.
     */
    class CursorEntry {
    public:
        CursorEntry() = default;

        CursorEntry(std::unique_ptr<ClusterClientCursor> cursor,
                    CursorType cursorType,
                    CursorLifetime cursorLifetime,
                    Date_t lastActive,
                    boost::optional<UserName> authenticatedUser,
                    UUID clientUUID,
                    boost::optional<OperationKey> opKey,
                    NamespaceString nss,
                    OperationContext* registrationOwner)
            : _cursor(std::move(cursor)),
              _cursorType(cursorType),
              _cursorLifetime(cursorLifetime),
              _lastActive(lastActive),
              _lsid(_cursor->getLsid()),
              _txnNumber(_cursor->getTxnNumber()),
              _opKey(std::move(opKey)),
              _nss(std::move(nss)),
              _originatingClient(std::move(clientUUID)),
              _authenticatedUser(std::move(authenticatedUser)),
              _registrationOwner(registrationOwner) {
            tassert(11052335, "Expected CursorEntry to own a cursor", _cursor);
        }

        CursorEntry(const CursorEntry&) = delete;
        CursorEntry& operator=(const CursorEntry&) = delete;

        CursorEntry(CursorEntry&& other) = default;
        CursorEntry& operator=(CursorEntry&& other) = default;

        bool isKillPending() const {
            // A cursor is kill pending if it's checked out by an OperationContext that was
            // interrupted.
            if (!_operationUsingCursor) {
                return false;
            }

            // Must hold the Client lock when calling isKillPending().
            std::unique_lock<Client> lk(*_operationUsingCursor->getClient());
            return _operationUsingCursor->isKillPending();
        }

        CursorType getCursorType() const {
            return _cursorType;
        }

        CursorLifetime getLifetimeType() const {
            return _cursorLifetime;
        }

        Date_t getLastActive() const {
            return _lastActive;
        }

        boost::optional<LogicalSessionId> getLsid() const {
            return _lsid;
        }
        boost::optional<TxnNumber> getTxnNumber() const {
            return _txnNumber;
        }

        boost::optional<OperationKey> getOperationKey() const {
            return _opKey;
        }

        const NamespaceString& getNamespace() const {
            return _nss;
        }

        /**
         * Returns a cursor guard holding the cursor owned by this CursorEntry for an operation to
         * use. Only one operation may use the cursor at a time, so callers should check that
         * getOperationUsingCursor() returns null before using this function. Callers may not pass
         * nullptr for opCtx. Ownership of the cursor is given to the returned
         * ClusterClientCursorGuard; callers that want to assume ownership over the cursor directly
         * must unpack the cursor from the returned guard.
         *
         * 'pinsSinceRegistration' should be false for a command that only touches the cursor
         * without taking it over (for example 'releaseMemory'), so a failed change stream rebuild
         * does not treat the replacement as adopted and leave it registered.
         */
        ClusterClientCursorGuard releaseCursor(OperationContext* opCtx,
                                               std::string_view commandName = "",
                                               bool pinsSinceRegistration = true) {
            invariant(!_operationUsingCursor);
            tassert(11052336, "Expected CursorEntry to own a cursor", _cursor);
            invariant(opCtx);
            _operationUsingCursor = opCtx;
            _commandUsingCursor = std::string{commandName};
            if (pinsSinceRegistration) {
                _pinnedSinceRegistration = true;
            }
            return ClusterClientCursorGuard(opCtx, std::move(_cursor));
        }

        /**
         * Creates a generic cursor from the cursor inside this entry. Should only be called on
         * idle cursors. The caller must supply the cursorId and namespace because the CursorEntry
         * does not have access to them.  Cannot be called if this CursorEntry does not own an
         * underlying ClusterClientCursor.
         */
        GenericCursor cursorToGenericCursor(CursorId cursorId, const NamespaceString& ns) const;

        OperationContext* getOperationUsingCursor() const {
            return _operationUsingCursor;
        }

        /**
         * An entry checked out by an operation owns no cursor until the operation returns it.
         */
        bool ownsCursor() const {
            return static_cast<bool>(_cursor);
        }

        /**
         * Distinguishes a rebuild replacement some operation pinned and returned from one that was
         * never pinned.
         */
        bool pinnedSinceRegistration() const {
            return _pinnedSinceRegistration;
        }

        /**
         * The operation that registered the cursor currently held by this entry. A transparent
         * rebuild overwrites its placeholder in place under the same id, so this records whose
         * replacement the entry holds and lets 'removeDetachedPlaceholder' remove only the calling
         * operation's replacement.
         */
        OperationContext* getRegistrationOwner() const {
            return _registrationOwner;
        }

        /**
         * Set when a transparent rebuild failed while another operation was using the replacement
         * without taking it over, so that return does not leave it registered.
         */
        void markRemoveOnReturn() {
            _removeOnReturn = true;
        }

        bool removeOnReturn() const {
            return _removeOnReturn;
        }

        /**
         * A kill requested for the cursor while an operation was using it. Recorded on the entry so
         * it survives the in-place replacement a transparent rebuild registers under the same id:
         * the operation holding the cursor may never return it (for example, a rebuild that loses
         * its re-checkout to a concurrent getMore), so whoever returns the replacement must still
         * close it.
         */
        bool killRequested() const {
            return _killRequested;
        }

        void markKillRequested() {
            _killRequested = true;
        }

        std::string_view getCommandUsingCursor() const {
            return _commandUsingCursor;
        }

        /**
         * Indicate that the cursor is no longer in use by an operation. Once this is called,
         * another operation may check the cursor out.
         */
        void returnCursor(std::unique_ptr<ClusterClientCursor> cursor) {
            tassert(11052337, "Cursor not available", cursor);
            tassert(11052338, "Expected CursorEntry to not own a cursor", !_cursor);
            invariant(_operationUsingCursor);

            _cursor = std::move(cursor);
            _operationUsingCursor = nullptr;
            _commandUsingCursor = "";
        }

        void setLastActive(Date_t lastActive) {
            _lastActive = lastActive;
        }

        const boost::optional<UserName>& getAuthenticatedUser() const {
            return _authenticatedUser;
        }

        const UUID& originatingClientUuid() const {
            return _originatingClient;
        }

    private:
        std::unique_ptr<ClusterClientCursor> _cursor;
        CursorType _cursorType = CursorType::SingleTarget;
        CursorLifetime _cursorLifetime = CursorLifetime::Mortal;
        Date_t _lastActive;
        boost::optional<LogicalSessionId> _lsid;
        boost::optional<TxnNumber> _txnNumber;

        /**
         * The client OperationKey from the OperationContext at the time of registering a cursor.
         */
        boost::optional<OperationKey> _opKey;

        NamespaceString _nss;

        /**
         * Current operation using the cursor. Non-null if the cursor is checked out.
         */
        OperationContext* _operationUsingCursor = nullptr;
        std::string _commandUsingCursor;

        /**
         * Distinguishes a rebuild replacement that another operation pinned and returned from one
         * that was never pinned.
         */
        bool _pinnedSinceRegistration = false;

        /**
         * Set when a transparent rebuild failed while another operation was using the replacement
         * without taking it over; the entry is removed when that operation returns the cursor.
         */
        bool _removeOnReturn = false;

        /**
         * Set when a kill was requested for the cursor while an operation was using it. Carried
         * onto an in-place rebuild replacement so the kill is not lost when the entry is replaced.
         */
        bool _killRequested = false;

        /**
         * The UUID of the Client that opened the cursor.
         */
        UUID _originatingClient;

        /**
         * The set of users authorized to use this cursor.
         */
        boost::optional<UserName> _authenticatedUser;

        /**
         * The operation that registered the entry's current cursor. Set on registration, including
         * the in-place replacement a transparent rebuild registers under the same id. Only that
         * operation may remove an unpinned replacement.
         */
        OperationContext* _registrationOwner = nullptr;
    };

    /**
     * Constructs an empty manager.
     *
     * Does not take ownership of 'clockSource'.  'clockSource' must refer to a non-null clock
     * source that is valid for the lifetime of the constructed ClusterCursorManager.
     */
    explicit ClusterCursorManager(ClockSource* clockSource);

    /**
     * Can only be called if the manager no longer owns any cursors.
     */
    ~ClusterCursorManager();

    /**
     * Kills and reaps all cursors currently owned by this cursor manager, and puts the manager
     * into the shutting down state where it will not accept any new cursors for registration.
     */
    void shutdown(OperationContext* opCtx);

    /**
     * Registers the given cursor with this manager, and returns the registered cursor's id, or
     * a non-OK status if something went wrong.
     *
     * 'cursor' must be non-null.  'cursorType' should reflect whether or not the cursor is
     * operating on a sharded namespace (this will be used for reporting purposes).
     * 'cursorLifetime' should reflect whether or not this cursor should be immune from the idle
     * cursor destruction procedure.
     *
     * If the OperationContext has a deadline set (from a maxTimeMS), stashes the remaining time
     * limit on 'cursor' for use in subsequent getMores.
     *
     * On an error return, kills 'cursor'.
     *
     * Does not block.
     */
    StatusWith<CursorId> registerCursor(OperationContext* opCtx,
                                        std::unique_ptr<ClusterClientCursor> cursor,
                                        const NamespaceString& nss,
                                        CursorType cursorType,
                                        CursorLifetime cursorLifetime,
                                        const boost::optional<UserName>& authenticatedUser);

    template <typename T>
    struct AuthzCheckPolicy;

    /**
     * Moves the given cursor to the 'pinned' state, and transfers ownership of the cursor to the
     * PinnedCursor object returned.  Cursors that are pinned must later be returned with
     * PinnedCursor::returnCursor().
     *
     * Only one client may pin a given cursor at a time.  If the given cursor is already pinned,
     * returns an error Status with code CursorInUse.  If the given cursor is not registered or has
     * a pending kill, returns an error Status with code CursorNotFound.
     *
     * Checking out a cursor will attach it to the given operation context.
     *
     * 'authChecker' is function that will be called to check whether the current client is
     * authorized to use this cursor, and if not, return an error status, which will cause
     * checkOutCursor to fail.
     *
     * If 'checkSessionAuth' is 'kCheckSession' or left unspecified, this function also checks if
     * the current session in the specified 'opCtx' has privilege to access the cursor specified by
     * 'id.' In this case, this function returns a 'mongo::Status' with information regarding the
     * nature of the inaccessibility when the cursor is not accessible. If 'kNoCheckSession' is
     * passed for 'checkSessionAuth,' this function does not check if the current session is
     * authorized to access the cursor with the given id.
     *
     * This method updates the 'last active' time associated with the cursor to the current time.
     *
     * 'pinsSinceRegistration' should be false for a command that only touches the cursor without
     * taking it over (for example 'releaseMemory'); see CursorEntry::releaseCursor().
     *
     * Does not block.
     */
    enum AuthCheck { kCheckSession = true, kNoCheckSession = false };
    template <typename T>
    StatusWith<PinnedCursor> checkOutCursor(CursorId cursorId,
                                            OperationContext* opCtx,
                                            std::function<Status(T)> authChecker,
                                            AuthCheck checkSessionAuth = kCheckSession,
                                            std::string_view commandName = "",
                                            bool pinsSinceRegistration = true);

    /**
     * Moves the given cursor to the 'pinned' state, and transfers ownership of the cursor to the
     * PinnedCursor object returned.  Cursors that are pinned must later be returned with
     * PinnedCursor::returnCursor().
     *
     * Only one client may pin a given cursor at a time.  If the given cursor is already pinned,
     * returns an error Status with code CursorInUse.  If the given cursor is not registered or has
     * a pending kill, returns an error Status with code CursorNotFound.
     *
     * Checking out a cursor will attach it to the given operation context.
     *
     * It does not check if the current client is authorized to use this cursor, assuming that this
     * check has already been done.
     */
    StatusWith<PinnedCursor> checkOutCursorNoAuthCheck(CursorId cursorId,
                                                       OperationContext* opCtx,
                                                       std::string_view commandName = "");

    /**
     * This method will find the given cursor, and if it exists, call 'authChecker', passing the
     * list of users authorized to use the cursor. Will propagate the return value of authChecker.
     */
    template <typename T>
    Status checkAuthCursor(OperationContext* opCtx,
                           CursorId cursorId,
                           std::function<Status(T)> authChecker);

    /**
     * Informs the manager that the given cursor should be killed.  The cursor need not necessarily
     * be in the 'idle' state, and the lifetime type of the cursor is ignored.
     *
     * If the given cursor is not registered, returns an error Status with code CursorNotFound.
     * Otherwise, marks the cursor as 'kill pending' and returns Status::OK().
     *
     * A thread which is currently using a cursor may not call killCursor() on it, but rather
     * should kill the cursor by checking it back into the manager in the exhausted state.
     *
     * May block waiting for other threads to finish, but does not block on the network.
     */
    Status killCursor(OperationContext* opCtx, CursorId cursorId);

    /**
     * Cleans up the entry a transparent in-place rebuild left under 'cursorId' after the rebuilding
     * getMore failed; 'opCtx' must be the operation that detached the cursor. This is a generic
     * cursor-manager facility for any transparent in-place rebuild, not specific to change streams
     * or end-of-transaction rebuilds. Removes the placeholder if no replacement was registered, and
     * kills and removes an idle replacement no operation pinned. A replacement another operation
     * adopted is left registered; one that only touched it (for example 'releaseMemory') is told to
     * remove it on return. A replacement another operation registered under the same id is left
     * untouched whether it is idle or in use: only the operation that registered an unpinned
     * replacement may remove it or mark it for removal on return.
     */
    void removeDetachedPlaceholder(OperationContext* opCtx, CursorId cursorId);

    /**
     * Same as 'killCursor' but with an 'authChecker' callback that can be used to recheck
     * authorization before the cursor is killed.
     */
    Status killCursorWithAuthCheck(OperationContext* opCtx,
                                   CursorId cursorId,
                                   KillCursorAuthzCheckFn authChecker);

    /**
     * Kill the cursors satisfying the given predicate. Returns the number of cursors killed.
     */
    std::size_t killCursorsSatisfying(
        OperationContext* opCtx, const std::function<bool(CursorId, const CursorEntry&)>& pred);

    /**
     * Informs the manager that all mortal cursors with a 'last active' time equal to or earlier
     * than 'cutoff' should be killed.  The cursors need not necessarily be in the 'idle' state.
     * The number of killed cursors is added to '_cursorsTimedOut' counter.
     *
     * May block waiting for other threads to finish, but does not block on the network.
     *
     * Returns the number of cursors that were killed due to inactivity.
     */
    std::size_t killMortalCursorsInactiveSince(OperationContext* opCtx, Date_t cutoff);

    /**
     * Kills all cursors which are registered at the time of the call. If a cursor is registered
     * while this function is running, it may not be killed. If the caller wants to guarantee that
     * all cursors are killed, shutdown() should be used instead.
     *
     * May block waiting for other threads to finish, but does not block on the network.
     */
    void killAllCursors(OperationContext* opCtx);

    /** Counts of open cursors managed by this, broken down by type. */
    OpenCursorStats getOpenCursorStats() const;

    /**
     * Appends sessions that have open cursors in this cursor manager to the given set of lsids.
     */
    void appendActiveSessions(LogicalSessionIdSet* lsids) const;

    /**
     * Returns a list of GenericCursors for all idle (non-pinned) cursors in the cursor manager.
     */
    std::vector<GenericCursor> getIdleCursors(
        const OperationContext* opCtx, MongoProcessInterface::CurrentOpUserMode userMode) const;

    std::pair<Status, int> killCursorsWithMatchingSessions(OperationContext* opCtx,
                                                           const SessionKiller::Matcher& matcher);

    /**
     * Returns a list of all open cursors for the given session.
     */
    stdx::unordered_set<CursorId> getCursorsForSession(LogicalSessionId lsid) const;

    size_t cursorsTimedOut() const;

private:
    using CursorEntryMap = stdx::unordered_map<CursorId, CursorEntry>;

    /**
     * Transfers ownership of the given pinned cursor back to the manager, and moves the cursor to
     * the 'idle' state.
     *
     * If 'cursorState' is 'Exhausted', the cursor will be destroyed.
     *
     * If 'isReleaseMemory' is true the last use date and last active will not be updated.
     *
     * Returns true if the cursor was destroyed by this call, false if it remains registered.
     *
     * Thread-safe.
     *
     * Intentionally private.  Clients should use public methods on PinnedCursor to check a cursor
     * back in.
     */
    bool checkInCursor(std::unique_ptr<ClusterClientCursor> cursor,
                       CursorId cursorId,
                       CursorState cursorState,
                       bool isReleaseMemory = false);

    /**
     * Will detach a cursor, release the lock and then call kill() on it.
     */
    void detachAndKillCursor(std::unique_lock<std::mutex> lk,
                             OperationContext* opCtx,
                             CursorId cursorId);

    /**
     * Returns a pointer to the CursorEntry for the given cursor.  If the given cursor is not
     * registered, returns null.
     *
     * Not thread-safe.
     */
    CursorEntry* _getEntry(WithLock, CursorId cursorId);

    /**
     * Allocates a new cursor id (a positive 64 bit number) that is not already in use.
     */
    CursorId _allocateCursorId();

    /**
     * Resolves the id to register the next cursor under. Consumes a forced id set by
     * 'setForcedCursorId', if any, and returns the iterator of an existing placeholder entry the
     * replacement must overwrite in place (or 'end()' when there is none). Otherwise allocates a
     * fresh, unused id.
     *
     * Not thread-safe.
     */
    std::pair<CursorId, CursorEntryMap::iterator> _resolveRegistrationCursorId(
        WithLock, OperationContext* opCtx);

    /**
     * De-registers the given cursor, and returns an owned pointer to the underlying
     * ClusterClientCursor object.
     *
     * If the given cursor is pinned, returns an error Status with code CursorInUse.  If the given
     * cursor is not registered, returns an error Status with code CursorNotFound.
     *
     * Not thread-safe.
     */
    StatusWith<ClusterClientCursorGuard> _detachCursor(WithLock,
                                                       OperationContext* opCtx,
                                                       CursorId cursorId);

    /**
     * Flags the OperationContext that's using the given cursor as interrupted.
     */
    void killOperationUsingCursor(WithLock, CursorEntry* entry);

    Status _killCursor(OperationContext* opCtx,
                       CursorId cursorId,
                       KillCursorAuthzCheckFn authChecker);

    // Clock source.  Used when the 'last active' time for a cursor needs to be set/updated.  May be
    // concurrently accessed by multiple threads.
    ClockSource* _clockSource;

    mongo::Atomic<size_t> _cursorsTimedOut{0};

    // Synchronizes access to all private state variables below.
    mutable std::mutex _mutex;

    bool _inShutdown{false};

    // Randomness source.  Used for cursor id generation.
    const int64_t _randomSeed;
    PseudoRandom _pseudoRandom;

    // Map from CursorId to CursorEntry.
    CursorEntryMap _cursorEntryMap;
};

/* For the killCursors command the list of users authorised to access the cursor is used to
 * check authorisation*/
template <>
struct ClusterCursorManager::AuthzCheckPolicy<AuthzCheckFnInputType> {
    static Status authzCheck(CursorEntry* entry, const AuthzCheckFn& authChecker) {
        // Note that getAuthenticatedUser() is thread-safe, so it's okay to call even if there's
        // an operation using the cursor.
        return authChecker(entry->getAuthenticatedUser());
    }
};

/* For the releaseMemory command the list of namespaces authorised to access the cursor is used
 * to check authorisation*/
template <>
struct ClusterCursorManager::AuthzCheckPolicy<ReleaseMemoryAuthzCheckFnInputType> {
    static Status authzCheck(CursorEntry* entry, const ReleaseMemoryAuthzCheckFn& authChecker) {
        // Note that getNamespace() is thread-safe, so it's okay to call even if there's
        // an operation using the cursor.
        return authChecker(entry->getNamespace());
    }
};

/* For the killCursors command, auth is evaluated against the cursor's *stored* namespace and its
 * authenticated owner — never the client-supplied request namespace. */
template <>
struct ClusterCursorManager::AuthzCheckPolicy<KillCursorAuthzCheckFnInputType> {
    static Status authzCheck(CursorEntry* entry, const KillCursorAuthzCheckFn& authChecker) {
        return authChecker({entry->getNamespace(), entry->getAuthenticatedUser()});
    }
};

/**
 * Forces the next 'registerCursor' on this operation context to use 'cursorId' instead of a fresh
 * id, so a caller that must preserve an existing cursor id (for example a change stream rebuild)
 * keeps the id the client already knows. Cleared by that registration.
 */
void setForcedCursorId(OperationContext* opCtx, CursorId cursorId);

/**
 * Clears any override set by 'setForcedCursorId'. Must be called once the caller is done so an
 * unconsumed override cannot be picked up by a later registration on the same operation context.
 */
void clearForcedCursorId(OperationContext* opCtx);

/**
 * Consumes and returns any override set by 'setForcedCursorId', or boost::none when there is none.
 */
boost::optional<CursorId> takeForcedCursorId(OperationContext* opCtx);

}  // namespace mongo
