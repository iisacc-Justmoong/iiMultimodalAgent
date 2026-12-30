# 소스 구조

작성한 공개 헤더와 구현은 `src/` 아래 책임별 디렉터리에 함께 둔다. 공통 API는 `API/`, 에이전트 런타임은 `Agent/Runtime/`, 메모리·세션·권한·도구·연동·확장 등은 `Agent/`의 각 하위 디렉터리에 둔다. MCP 전송은 `MCP/`, 이미지 로딩 내부 계약은 `Media/Detail/`, 실패 진단은 `Diagnostics/`에 둔다.

빌드 중에는 기존 `<iiMultimodalAgent/agent/...>`, `<iiMultimodalAgent/mcp/...>` 등 공개 include 경로를 생성 헤더로 연결하며, 설치 시에는 원본 공개 헤더를 기존 경로에 배치한다. `iiMultimodalAgent.source_layout`은 소스 분류와 중복 디렉터리 재발을 검사한다. 이 구조 변경 자체는 모델 추론이나 플랫폼 지원을 검증하지 않는다.

## 마운트 소스의 소유권

- `src/Agent/Runtime/RuntimeMount.h`는 호스트용 API, `TurnLoop.h`는 저장 세션과 메모리 대화가 공유하는 턴 진행 계약이다.
- `src/Agent/Harness/`가 Core 구독, 권한 검증, 프로세스·컨트롤 조회, 동작과 플러그인을 담당한다. `MountedTools.cpp`는 실행별 도구를 기존 엔진의 레지스트리에 연결한다.
- `src/python/AgentBindings.cpp`와 `SessionBridge.cpp`는 동일한 확장 모듈로 빌드한다. 이전 import 경로는 공개 객체를 다시 내보낸다. 배포와 호환 헤더는 `cmake/RuntimeMount.cmake`에서 관리한다.
- 자체 앱 인터페이스와 입력 수집기의 연동은 [소비자 예제](../example/host/src/Bindings.cpp)에 둔다. 모듈은 이 두 SDK에 의존하지 않는다.

---
수정: Codex (GPT-6) · 2026-12-30 16:40 KST · 에이전트 내부의 마운트·플랫폼·Python 책임 구분

## 작성·변경 기록

- 변경: Codex | 2026-12-30T16:40:32+09:00 | 에이전트 내부의 마운트·플랫폼·Python 책임 구분.
