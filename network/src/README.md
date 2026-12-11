# 미러전 아레나 (C11 + SDL2, TCP)

Linux 컨테이너에서 C11 + SDL2로 만든 멀티 대전 게임입니다.
TCP 매치메이킹(방 생성·입장·레디·팀 변경), 서버 권한 경기 시뮬레이션(20틱), 스냅샷 보간 렌더링까지 구현되어 있습니다.
기획은 `미러전 아레나 게임 기획서 (정리본).docx` v0.3, 메시지는 `매치메이킹 프로토콜 명세서.docx` v0.3,
모듈 구조는 `matchmaking_class_diagram.drawio`를 따릅니다.

## 파일 역할

| 파일 | 역할 |
|---|---|
| `src/main.c` | 실행 인수, SDL/X11/OpenGL 초기화, 씬(타이틀·방 생성·로비·방·경기·결과) 입력·갱신·그리기, 서버 모드 상태 화면 |
| `src/room_protocol.h/.c` | TCP 송수신(`tcp_queue`, `tcp_flush`, `tcp_read_line`), 메시지·오류·모드 이름 변환, 이름 검사 |
| `src/room_server.h/.c` | 매칭 서버: 접속 수락·수신 감시(epoll), 요청 처리, 방 상태 전환(WAITING → STARTING → PLAYING), 경기 틱·스냅샷 전송, 측정값 |
| `src/record.h/.c` | 게임 기록 저장 (저장 1번에 약 500ms, 저장 스레드와 작업·완료 큐) |
| `src/room_client.h/.c` | 클라이언트 연결, 요청 전송, 응답·알림을 이벤트(`ClientEvent`)로 변환 |
| `src/match.h/.c` | 서버 권한 경기 시뮬레이션: 이동·벽 미끄러짐, Q 스윕 충돌, 점멸, 아이템, 부활, 서든데스, 스냅샷 문자열 |
| `src/game.h/.c` | 클라이언트 경기 화면: 스냅샷 수신·100ms 보간, 맵·플레이어·HUD·킬 로그 |
| `src/font.h/.c` | 내장 5×7 비트맵 글꼴 (ASCII만, 소문자는 대문자로 표시) |
| `src/ui.h/.c` | 버튼·입력칸·원 그리기 도우미 |
| `tests/smoke.c` | 화면 없이 프로토콜·경기 판정·서버/클라이언트 왕복을 확인하는 테스트 |
| `tests/cli.sh` | 실행 인수 계약 확인 |
| `run.sh` | 프로젝트 폴더로 이동하고 실행 인수를 그대로 전달 |

## 작업·빌드

컨테이너에 `cmake`, `pkg-config`, `libsdl2-dev`가 필요합니다.

```bash
cd /workspace/my-game
cmake -S . -B build-linux
cmake --build build-linux -j
ctest --test-dir build-linux --output-on-failure
```

## 실행

Windows의 VcXsrv를 켜고 기존 안내대로 `ssh -Y`와 `XAuthLocation` 옵션으로 접속합니다.
서버를 먼저 켠 뒤 클라이언트를 켭니다. 포트는 TCP와 UDP 모두 7777이며 `TCP_ROOM_PORT`로 바꿀 수 있습니다.
경기 스냅샷은 UDP로, 나머지 메시지와 입력은 TCP로 보냅니다. UDP가 막혀 있으면 스냅샷도 자동으로 TCP로 옵니다.

```bash
# 매칭·경기 서버 (창에 접속자 수와 방 목록 표시, Esc로 종료)
./run.sh --server
# 클라이언트
./run.sh --client --ip=10.77.0.11
```

주소 우선순위는 `--ip` → `TCP_ROOM_HOST` → `127.0.0.1`입니다. `--help`도 지원합니다.

## 3주차 실험 (게임 성능 최적화)

실습 부하 도구 `tools/idle_tcp_clients.py`로 서버 부하를 관찰할 수 있게 맞췄고, select의 문제는 epoll로 해결했습니다 (11. epoll 기반의 서버 구현).

- **접속 인사**: 접속하자마자 서버가 `CONNECTED\t접속번호`, `ROOMS\t방 개수` 두 줄을 보냅니다. 도구는 이 두 줄을 받아야 로비 접속으로 셉니다. 우리 클라이언트는 모르는 메시지라 무시합니다.
- **동시 접속 1024명**: 로비 더미 1000명 + 경기 클라이언트 2명을 받을 수 있게 늘렸습니다 (`MAX_CLIENTS`). 송수신 버퍼는 32KB씩입니다.
  서버는 시작할 때 프로세스의 열린 파일 수 제한을 1088개 이상으로 올립니다. 올리지 못하면 경고를 찍으니 그때는 `ulimit -n 2048` 후 실행하세요.
- **epoll (select 대체)**: 서버 시작 때 `epoll_create`로 인스턴스를 만들고, 리스닝·UDP 소켓과 접속자 소켓을 접속할 때 한 번만 `epoll_ctl(ADD)`로 등록합니다(끊길 때 `DEL`). 매 갱신에는 `epoll_wait(timeout 0)`가 이벤트가 생긴 소켓만 돌려주므로, 로비에 조용히 붙어 있는 1000명은 넘기지도 훑지도 않습니다. 레벨 트리거(`EPOLLIN`)라 한 번에 다 못 읽은 데이터는 다음 갱신에 다시 알려 줍니다. select처럼 소켓 번호 1024 제한도 없습니다.
- **기록 저장 (약 500ms) → 저장 스레드로 해결**: 경기가 끝날 때와 `DEMO_SAVE` 요청을 받을 때 `game_records.txt`에 한 줄을 쓰고, 한 번에 500ms가 걸리게 합니다 (`SAVE_DELAY_MS` 환경 변수로 변경, 예: `SAVE_DELAY_MS=500 ./run.sh --server`).
  - 메인 스레드는 저장 작업을 큐에 넣고 바로 다음 일을 합니다. 저장 스레드(pthread)가 큐에서 꺼내 저장하고(mutex + 조건 변수), 끝난 결과를 완료 큐에 넣습니다. 메인 스레드가 매 갱신마다 완료 큐를 확인해 `OK\tSAVE`로 답합니다. 소켓은 메인 스레드만 만지므로 소켓에는 잠금이 필요 없습니다.
  - 같은 접속의 이전 저장이 끝나기 전에 또 요청하거나 대기 큐(64개)가 가득 차면 `ERROR\tSAVE_BUSY`로 답하고, 도구는 다시 시도합니다.
  - 그래서 저장 중에도 경기 틱(50ms)과 송수신이 멈추지 않습니다. 비교 실험용으로 `SAVE_THREAD=0 ./run.sh --server`로 켜면 예전처럼 메인 스레드에서 저장해 저장마다 약 500ms씩 멈춥니다.
- **측정값**:
  - 서버 창: `LOOP GAP MAX`(최근 1초 동안 가장 길었던 루프 간격, 정상 5~20ms), `EPOLL FDS`(등록된 소켓 수), `EVENTS`(이번 갱신의 이벤트 수), `SAVES`(저장 수, 마지막 저장 시간, 대기 작업 수, 저장 방식)
  - 서버 터미널: 5초마다 `[server] clients … | max loop gap … ms | saves … (… save thread)` 한 줄
  - 클라이언트 경기 화면 오른쪽 아래: `SNAPSHOT GAP`(스냅샷 도착 간격, 정상 약 50ms)

```bash
# 서버 컨테이너
./run.sh --server
# 클라이언트 컨테이너: 게임 2개를 켜서 1:1 경기를 시작한 뒤
python3 tools/idle_tcp_clients.py --ip=서버IP --count 1000      # 로비 1000명 (epoll로 해결)
python3 tools/idle_tcp_clients.py --ip=서버IP --save-count 1    # 저장 반복 (저장 스레드로 해결)
```

## 조작

| 화면 | 입력 |
|---|---|
| 타이틀 | 이름 입력(영문·숫자·`_`·`-`, 12자), [CHARACTER]로 색 선택, [CREATE ROOM] / [JOIN LOBBY], Esc 종료 |
| 방 생성 | 방 이름 입력(16자), 모드 1V1 / 2V2 / FFA 5 선택, Enter 또는 [CREATE], Esc 취소 |
| 로비 | 방 클릭으로 입장, [REFRESH], Esc 또는 [BACK] |
| 방 | [READY] 토글, 2V2는 [SWITCH TEAM], Esc 또는 [LEAVE]. 정원이 차고 전원이 레디하면 3초 뒤 시작 |
| 경기 | 마우스 좌클릭 이동(누르고 있으면 커서를 계속 따라감), Q 커서 방향 투사체, F 또는 D 커서 방향 점멸, Esc 나가기(중도 이탈) |
| 결과 | Enter 또는 [OK]로 방 화면 복귀 |

## 렌더링
- X11 + `LIBGL_ALWAYS_INDIRECT=1` + SDL OpenGL 렌더러를 사용합니다. 창은 1280×720이며 1600×900 맵을 0.8배로 그립니다.
- 소프트웨어 렌더러로 자동 전환하지 않습니다. 생성 실패 시 VcXsrv의 Native opengl과 X11/GLX 지원을 확인하세요.
- 빌드 환경에 글꼴 라이브러리가 없어 화면 글자는 내장 ASCII 글꼴로만 그립니다. 그래서 이름과 방 이름도 ASCII로 제한합니다.
