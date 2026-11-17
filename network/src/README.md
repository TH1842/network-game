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
| `src/room_server.h/.c` | 매칭 서버: 접속 수락, 요청 처리, 방 상태 전환(WAITING → STARTING → PLAYING), 경기 틱·스냅샷 전송 |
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
