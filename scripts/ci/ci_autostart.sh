#!/usr/bin/env bash
exec 1>&2

if test -z "$XEON_PID"; then
	echo "XEON_PID not set" >&2
	exit 1
fi

echo "Running with pid $XEON_PID"

# Runtime tests
echo "Executing foot"
foot sh -c 'sleep 1; exit'
echo "Foot exited with $?"

echo "Killing xeon"
kill -s TERM $XEON_PID
