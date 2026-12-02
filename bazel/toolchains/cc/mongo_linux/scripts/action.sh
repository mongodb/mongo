#!/bin/bash
# Record the shell pid so the host can cancel the action, forward TERM/INT to the
# tool's process group, and clean up both PID files when the tool exits.
# Use Bash's default search path for launcher utilities. An action can supply a PATH
# with only the compiler directory, which the tool itself must still receive unchanged.
pidfile="$1"
groupfile="$2"
shift 2
child=""
cancelled=0
forward_signal() {
    cancelled="$2"
    if [[ -s "$groupfile" ]]; then
        kill -"$1" -- "-$(command -p cat "$groupfile")" 2>/dev/null || true
    elif [[ -n "$child" ]]; then
        # setsid makes the action process the process-group leader. This fallback covers
        # the short interval before the action can publish its process group.
        kill -"$1" -- "-$child" 2>/dev/null || true
    fi
}
trap 'forward_signal TERM 143' TERM
trap 'forward_signal INT 130' INT
echo "$$" >"$pidfile"
if [[ "$cancelled" -ne 0 ]]; then
    command -p rm -f "$pidfile"
    exit "$cancelled"
fi
# Publish the action's process group before executing the tool. All of the tool's
# descendants inherit this group, so cancellation cannot leave a grandchild running.
command -p setsid -- /bin/bash -c 'echo "$$" > "$1"; shift; exec "$@"' action-process "$groupfile" "$@" &
child=$!
if [[ "$cancelled" -ne 0 ]]; then
    forward_signal TERM "$cancelled"
fi
wait "$child"
rc=$?
# Bash can return from wait when a trapped signal is handled even though the child is
# still running. Keep waiting so the pid files are not removed while cancellation is
# still in progress.
while kill -0 "$child" 2>/dev/null; do
    wait "$child"
    rc=$?
done
command -p rm -f "$pidfile" "$groupfile"
exit "$rc"
