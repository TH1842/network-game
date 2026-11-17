#!/bin/sh
# 실행 인수 계약 확인: 화면 없이 끝나는 경우만 검사한다.
exe="$1"
fail=0

expect() {
    want="$1"
    shift
    env -u DISPLAY "$@" >/dev/null 2>&1
    got=$?
    if [ "$want" = 0 ] && [ "$got" != 0 ]; then
        echo "FAIL (expected success): $*"
        fail=1
    elif [ "$want" = 1 ] && [ "$got" = 0 ]; then
        echo "FAIL (expected failure): $*"
        fail=1
    fi
}

expect 0 "$exe" --help
expect 1 "$exe" --unknown
expect 1 "$exe" --server --ip=10.0.0.1
expect 1 "$exe" --client --ip=not-an-ip
expect 1 "$exe" --client --ip=0.0.0.0
expect 1 "$exe" --client --ip=224.0.0.1
expect 1 env TCP_ROOM_PORT=99999 "$exe" --client
# DISPLAY가 없으면 창을 만들지 않고 실패해야 한다
expect 1 "$exe" --client --ip=127.0.0.1

if [ "$fail" = 0 ]; then
    echo "cli: all checks passed"
fi
exit "$fail"
