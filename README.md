# UNIX P2P VoIP

PortAudio + fork + Pipe/UDP 기반 1:1 음성 통화 프로그램.

## 빌드

```bash
# macOS
brew install portaudio
# Ubuntu
sudo apt install portaudio19-dev pkg-config

make
```

## 실행

| 명령 | 동작 |
|---|---|
| `make run` 또는 `./voicechat` | 로컬 루프백 테스트 (마이크 → pipe → 스피커, 10초) |
| `make run-udp-local` | 127.0.0.1로 자기 자신에게 UDP 통화 (Ctrl+C로 종료) |
| `./voicechat <상대IP> [상대포트] [내포트]` | UDP 음성 통화 (기본 포트 5000, Ctrl+C로 종료) |

하울링 방지를 위해 이어폰 사용을 권장합니다.

## 네트워크 구조 (feature/network)

```
[송신 프로세스] 마이크 → capture_read → net_send_frame ──UDP──▶ 상대
[수신 프로세스] 상대 ──UDP──▶ net_recv_frame → playback_write → 스피커
```

- 패킷 = 헤더 8바이트(매직 `VCHT` + 프레임 번호) + PCM 1024바이트, 모두 네트워크 바이트 오더
- 수신 측은 프레임 번호로 손실(Lost)·지연 도착(Late)·잘못된 패킷(Invalid)을 집계하고 약 5초마다 출력
- 지연 도착 패킷은 재생하지 않고 버림, 상대가 재시작해 번호가 크게 되돌아가면 자동 재동기화

## 테스트 체크리스트

> **⚠️ 아래 미체크 항목은 아직 사람이 직접 확인하지 않았습니다.**
> 프로그램 로그만으로는 소리가 실제로 나는지 알 수 없습니다.
> macOS는 마이크 권한이 없으면 에러 없이 무음만 보내기 때문입니다.

### macOS (자동 확인 완료)
- [x] PortAudio 설치 및 `make` 빌드 (경고 없음)
- [x] `make run` 정상 종료, Overflow 0 / Underflow 0
- [x] `make run-udp-local` 7초: 수신 214프레임, 손실 0%, Ctrl+C로 정상 종료
- [x] 손실 감지 로직: 조작한 패킷으로 Lost/Late/Invalid/재동기화 값 일치

### 직접 확인 필요
- [ ] **`make run` 실행 시 내 목소리가 이어폰으로 들림** (안 들리면: 시스템 설정 → 개인정보 보호 및 보안 → 마이크에서 터미널/VSCode 허용)
- [ ] **`make run-udp-local` 실행 시 내 목소리가 들림**
- [ ] Ubuntu에서 빌드 및 `make run` 동작
- [ ] Ubuntu ↔ macOS 양방향 통화 (같은 네트워크, 양쪽에서 `./voicechat <상대IP>`)
- [ ] 양방향 통화 시 손실률·지연 체감 기록
- [ ] macOS 방화벽 / Ubuntu `ufw`에서 UDP 5000 허용 여부 확인
