#!/bin/sh
# 프로젝트 폴더로 이동하고 실행 인수를 그대로 전달한다.
cd "$(dirname "$0")" || exit 1
exec ./build-linux/tcp_room_game "$@"
