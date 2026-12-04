# Linux epoll 룸 서버

C++17과 Linux `epoll`로 구현한 로컬 TCP 룸 서버다. 여러 클라이언트가 룸에 입장해 좌표를 갱신하면, 서버는 같은 룸의 다른 클라이언트에 위치를 전달한다. 단일 이벤트 루프가 소켓, 수신 버퍼, 송신 큐, 룸 멤버십을 관리한다.

## 빌드와 실행

Linux 또는 WSL2에서 C++17 컴파일러, CMake 3.16 이상, Python 3를 준비한다. Ubuntu에서 필요한 패키지는 `build-essential cmake python3`이다. Python 없이 서버와 CLI만 빌드하려면 CMake 구성에 `-DBUILD_TESTING=OFF`를 추가한다.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
(cd build && ctest --output-on-failure -V)
```

터미널 하나에서 서버를 실행한다. 세 개의 다른 터미널에서 각각 CLI를 실행한다. 기본 포트는 `9000`이며 서버와 CLI 모두 첫 인수로 포트를 받는다. 서버에 `0`을 주면 운영체제가 할당한 포트를 시작 로그에 출력한다.

```sh
./build/room_server 9000
./build/room_client 9000
```

| CLI | 입력 | 확인할 출력 |
| --- | --- | --- |
| A | `join 7` | `Joined room 7 as client <id>` |
| B | `join 7` | 룸 7 입장 확인 |
| C | `join 8` | 룸 8 입장 확인 |
| A | `move 10 -20` | B에만 `Client <A의 id> moved to (10, -20)` 출력 |
| B | `move -2 3` | A에만 B의 좌표 출력 |
| A | `leave` | A에 `Left room`, B에 A의 퇴장 출력 |
| A | `join 7` 후 `quit` | A 연결이 닫히고 B에 A의 퇴장 출력 |

`leave`는 TCP 연결을 유지하므로 같은 CLI에서 다시 입장할 수 있다. `quit` 또는 표준 입력 EOF는 CLI를 종료한다. 서버는 `Ctrl+C`로 종료한다.

## 와이어 프로토콜

한 프레임은 `[본문 길이 u16][메시지 유형 u8][페이로드]`로 구성한다. 본문 길이는 유형 바이트를 포함하고 길이 필드 자체를 제외한다. 허용 본문 크기는 **1~64바이트**, 전체 프레임은 최대 **66바이트**다. 모든 다중 바이트 정수는 네트워크 바이트 순서(big-endian)이며, `i32`는 2의 보수로 인코딩한다. 룸 ID는 `1`부터 `4294967295`까지다. 클라이언트 ID는 서버가 연결마다 부여한다.

| 유형 | 방향 | 페이로드 필드 순서 |
| --- | --- | --- |
| `0x01 JOIN` | CLI → 서버 | 룸 ID `u32` |
| `0x02 MOVE` | CLI → 서버 | X `i32`, Y `i32` |
| `0x03 LEAVE` | CLI → 서버 | 없음 |
| `0x81 JOINED` | 서버 → 입장한 연결 | 룸 ID `u32`, 클라이언트 ID `u32` |
| `0x82 POSITION` | 서버 → 같은 룸의 다른 연결 | 클라이언트 ID `u32`, X `i32`, Y `i32` |
| `0x83 LEFT` | 서버 → 명시적으로 퇴장한 연결 | 없음 |
| `0x84 MEMBER_LEFT` | 서버 → 룸에 남은 연결 | 퇴장한 클라이언트 ID `u32` |
| `0xFF ERROR` | 서버 → 요청한 연결 | 오류 코드 `u32` |

오류 코드 `1`은 잘못된 명령, 페이로드 크기 또는 룸 ID, `2`는 이미 룸에 입장한 상태, `3`은 룸 입장이 필요한 상태다. 길이 필드가 `0`이거나 `64`를 초과하면 즉시 연결을 정리한다. 위치는 각 `MOVE` 시점에 룸의 현재 멤버에게 전달하며 이후 입장자에게는 입장 시점 이후의 갱신부터 보인다.

## 연결부터 종료까지

1. `accept4`가 비차단 소켓을 만들면 서버가 `EPOLLIN | EPOLLRDHUP`를 등록한다. 이벤트에는 fd 대신 연결 ID를 싣는다. 같은 `epoll_wait` 배치에 이미 닫은 연결의 이벤트가 남아도, ID로 조회하면 재사용된 fd를 다른 연결로 처리하는 일을 피할 수 있다.
2. 읽기 준비 시 `recv`한 바이트를 연결의 `FrameDecoder`에 누적한다. 완성된 프레임을 순서대로 꺼내고 헤더나 본문의 일부만 도착했다면 다음 읽기까지 보관한다. 연결 하나가 루프를 오래 점유하지 않도록 이벤트당 읽기 횟수를 제한한다. 읽을 데이터가 남아 있으면 level-triggered `epoll`이 다시 알린다.
3. `JOIN`은 멤버십을 추가한다. `MOVE`는 같은 룸에 있는 다른 연결의 송신 큐에 좌표 프레임을 넣는다. 큐가 비어 있던 연결에 데이터가 생길 때만 `EPOLLOUT`을 추가한다. `send`가 일부만 기록하면 맨 앞 프레임의 오프셋을 전진시킨다. `EAGAIN`이면 오프셋을 보존하고 돌아오며, 큐를 비우면 쓰기 감시를 해제한다.
4. 명시적 `LEAVE`는 룸 멤버십을 제거하고 남은 멤버에게 알린다. EOF, 소켓 오류, 잘못된 길이, 연결별 송신 큐 한도 초과도 같은 룸 정리 경로를 거친다. 연결 정리는 방송 순회가 끝난 뒤 실행되며, 빈 룸을 삭제하고 epoll에서 연결을 제거한 뒤 소켓을 닫는다.

IPv4 루프백에만 바인딩하고 연결은 최대 128개로 제한한다. 연결별 사용자 공간 송신 큐의 한도는 전송 대기 중인 데이터 **64 KiB**다. 새 프레임으로 한도를 초과할 연결을 종료하고 대기 중인 프레임은 폐기한다. TCP 반쪽 닫기를 포함해 `recv == 0`이면 연결 전체를 정리하므로 대기 응답을 끝까지 보내지 않는다. 이 버전은 송신 큐 한도로 느린 수신자를 처리하고, 유휴 타임아웃은 두지 않는다. 프로젝트 범위는 로컬 실행과 소수의 CLI 검증이다.

## Windows IOCP 프로젝트와 비교

기존 Windows 코드의 `GW/SYJ/Server`를 기준으로 비교했다. `IocpCore`, `Session`, `GameSession`에서 Windows 흐름을 확인할 수 있으며, 이 저장소에서는 `Server`, `FrameDecoder`, `SendQueue`가 대응한다.

| 관점 | 기존 Windows IOCP | Linux epoll 룸 서버 |
| --- | --- | --- |
| 수신 루프 | `Session::RegisterRecv`가 `OVERLAPPED`와 수신 버퍼를 연결해 `WSARecv`를 요청한다. `IocpCore::Dispatch`가 `GetQueuedCompletionStatus`로 완료된 작업과 바이트 수를 받고, `Session::ProcessRecv`가 버퍼를 소비한 뒤 다시 수신을 등록한다. | `Server::dispatch`가 `epoll_wait`가 반환한 읽기 준비 상태를 받아 `recv`를 직접 호출한다. 호출이 반환한 바이트를 `FrameDecoder`에 넣으며 다음 읽기에도 `EPOLLIN` 등록은 유지된다. |
| 송신 버퍼 | `Session::RegisterSend`가 큐의 `SendBufferRef`들을 `SendEvent::sendBuffers`에 옮긴 뒤 `WSASend`를 요청한다. `ProcessSend`가 완료 시점에 그 참조를 해제하고 다음 큐를 처리한다. | `SendQueue::flush`가 `send`의 반환 바이트 수만큼 큐 맨 앞의 오프셋을 옮긴다. 남은 바이트는 큐에 두고 쓰기 준비 통지 때 이어 보내며, 큐가 비면 `EPOLLOUT`을 해제한다. |
| 연결 정리 | `Session::Disconnect`가 소켓을 닫고 서비스에서 세션을 제거한다. 대기 중인 IOCP 이벤트는 완료를 처리할 때까지 세션과 버퍼 참조를 유지한다. `GameSession::OnDisconnected`는 `GRoom->DoAsync`로 룸 퇴장을 등록한다. | `Server::disconnect_marked`가 같은 이벤트 루프에서 룸 멤버십, epoll 등록, 소켓을 정리한다. 이후 도착한 배치 이벤트는 연결 ID가 없으면 건너뛴다. |

API 자료는 [Linux `epoll(7)`](https://man7.org/linux/man-pages/man7/epoll.7.html)과 [Microsoft I/O Completion Ports](https://learn.microsoft.com/en-us/windows/win32/fileio/i-o-completion-ports)를 참고했다. 이 프로젝트의 검증 범위는 기능과 이벤트 처리 구조이며, 처리량과 지연 시간은 비교 측정하지 않았다.

## 테스트

Alpine Linux 3.23 (i686, Linux 6.18) 게스트에서 GCC 15.2와 CMake 4.1.3으로 Release 빌드를 완료했다. CTest 결과는 **2개 중 2개 통과**다. 게스트의 CPU 명령어 제약에 맞춰 CMake가 사용하는 RHash 라이브러리는 SHA 확장 명령을 끄고 빌드했다.

| CTest | 검증 범위 | 코드 |
| --- | --- | --- |
| `transport` | 헤더 및 본문 분할, 연속 프레임, 최대·최소 좌표, 길이 검증. 작은 송신 버퍼를 가진 실제 비차단 `socketpair`에서 짧은 쓰기와 `EAGAIN`을 유도한 뒤 `EPOLLOUT`으로 재개해 전체 바이트의 순서와 일치 여부를 검사한다. | [transport.cpp](tests/transport.cpp) |
| `rooms` | 루프백 TCP 연결 세 개의 상호 갱신과 다른 룸 격리, 명시적 퇴장, 룸 이동, 연결 종료와 잘못된 프레임 처리, 실제 CLI 송수신을 검사한다. | [rooms.py](tests/rooms.py) |

## 포트폴리오 소개

> Linux 비차단 TCP 소켓과 level-triggered epoll로 룸 서버를 구현했습니다. 단일 이벤트 루프에서 연결별 프레임 디코더와 송신 큐, 룸 멤버십을 관리합니다. 같은 룸의 클라이언트 간 위치 전달과 연결 종료 시 퇴장을 검증하고, 작은 소켓 버퍼에서 부분 송신과 `EAGAIN`을 재현했습니다. 기존 Windows 프로젝트의 `WSARecv`·`WSASend` 완료 처리 및 버퍼 수명과 Linux에서 준비 통지 후 직접 호출하는 `recv`·`send` 경로를 코드 단위로 비교했습니다.
