# iiMultimodalAgent 런타임 마운트

## 어떤 API를 선택하는가

`iiMultimodalAgent` 0.1.3은 대화 세션과 iiSDKCore 마운트를 함께 제공한다. 앱이 기존 에이전트에 권한을 부여하는 단위는 `Engine::runMounted` 호출 한 번이다. 대화 저장소와 Core의 수명은 서로 독립적이다.

- 일반 대화는 `Engine::run`을 사용한다. 실행 중인 앱이나 Core를 관찰할 필요가 있는 요청에만 `Engine::runMounted`로 `RuntimeMount`를 전달한다.
- 두 호출은 같은 `Engine`, 모델, 세션 ID, 도구 실행기, 훅, iiDecision, 승인 정책과 메시지 저장소를 사용한다. 어느 호출로 대화를 이어도 이전 도구 결과를 읽을 수 있다. 이전 요청의 실행 권한까지 복원하지는 않는다.
- 호스트가 직접 모델 콜백을 구동하던 기존 코드는 `RuntimeMount::execute(Start)`를 유지할 수 있다. 이 방식은 마운트 내부에 제한된 이력을 보관한다. 저장 세션을 이어갈 때는 한 세션 ID로 `Engine`을 사용한다. 메모리 이력을 저장 세션으로 자동 이전하지 않는다.
- 두 방식은 [턴 진행 코드](../src/Agent/Runtime/TurnLoop.h), 도구 목록, 호출 검증, [네이티브 실행 코드](../src/Agent/Harness/Dispatch.cpp)와 Core 구독을 공유한다. 저장 세션에서는 [MountedTools](../src/Agent/Harness/MountedTools.cpp)가 각 호출을 기존 도구 계약으로 변환한다.
- 모델은 도구 이름과 문자열 인수만 제안한다. 접근할 앱, 승인자, 사용자 신원, 플러그인 바이너리와 런타임의 소유자는 호스트가 정한다.

## C++ 호스트

호스트는 `iiSDKCore::Runtime`을 포함한 통합 대상을 링크한다. [전체 앱 연동 예제](../example/host/src/HostTests.cpp)와 [최소 메모리 대화 예제](../example/conversation.cpp)는 서로 다른 호스트 방식의 예이다.

```cmake
find_package(iiMultimodalAgent 0.1.3 CONFIG REQUIRED)
target_link_libraries(MyHost PRIVATE iiMultimodalAgent::iiMultimodalAgent)
```

아래 함수는 호스트가 만든 엔진과 세션, 살아 있는 Core와 이벤트 루프를 받는다. 호스트가 구동하는 이벤트 루프 스레드를 결과 대기로 막지 않는다.

```cpp
#include <iiMultimodalAgent>

namespace a = iiMultimodalAgent::agent;
namespace h = a::harness;

a::RunHandle readRuntime(a::Engine& engine, const QString& sessionId,
                         ii::runtime::Runtime& core, ii::runtime::EventLoop& loop) {
    h::Config config;
    config.inspect = h::Grant::allow;
    auto mount = std::make_shared<a::RuntimeMount>(core, loop, std::move(config));
    return engine.runMounted({sessionId, "Report current worker and queue counts."}, mount);
}
```

모델이 도구를 선택하고 엔진의 [의사결정 게이트](DecisionGate.md)와 권한 검사를 모두 통과해야 관찰이 일어난다. 기본 정책은 호스트가 실행과 도구의 가치·비용·확률을 제공하지 않으면 `deferred`를 반환한다. 신뢰할 수 있는 값을 호스트에서 주입한다. 호스트가 직접 관찰할 때에는 마운트를 보관하고 `mount->execute(h::Observe{})`의 `snapshot`을 읽는다.

### 수명과 실행 순서

1. 호스트는 Core, 이벤트 루프, 사용자별 정책, 선택한 앱의 식별 정보와 접근 어댑터를 준비한다.
2. `RuntimeMount` 생성 시 Core 세션 하나를 만들고 `ComputeRouter`에 이 런타임만 등록한다. 설정이 잘못됐거나 모니터 신호 슬롯 확보에 실패하면 생성에 실패한다.
3. 호스트가 이벤트 루프를 계속 구동한다. 최초 신호와 변경 신호가 처리될 때 `samples`가 증가한다. 기본 `coalesce` 50 ms는 연속 신호를 합치는 최소 간격이다. 유휴 상태에서 모델을 반복 호출하지 않는다.
4. 한 마운트에는 한 번에 한 실행만 허용한다. 실행 중에도 호스트 관찰은 가능하다. 중복 실행과 슬롯 변경은 거절한다. 메모리 대화가 승인을 기다리는 동안에도 마운트는 사용 중이다.
5. `RunHandle::cancel()` 또는 Core 세션 중지는 실행 취소로 전달된다. 제공자는 중지 신호에 협조해야 한다. 이미 OS가 수락한 명령은 완료될 수 있다. 종료 시 호스트가 실행 완료를 확인하고 마운트, 이벤트 루프, 런타임 순으로 정리한다. 마운트가 호스트 런타임을 정지하지는 않는다.

`monitoring`은 구독과 루프의 준비 상태를 나타낸다. 실제 신호 처리 여부는 작업 전후의 `samples`로 확인한다. 마운트를 보관한 채 여러 저장 요청에서 순차적으로 다시 전달할 수 있다. 마운트와 사용자별 플러그인을 다른 사용자에게 넘기지 않는다.

## 도구와 권한

모든 기본 권한은 `Grant::deny`이다. `ask`는 해당 동작에 대한 검토를 요구하고 `allow`는 마운트 수준에서 허용한다. 호스트의 `authorize`는 허용 범위를 좁힐 수 있다. 저장 세션의 도구 필터, 계획 모드, 명시적 거부, 훅, 의사결정과 권한 정책은 계속 적용된다. 도구 입력은 `{"argument":"..."}`이다.

- `runtime.inspect`는 빈 인수로 전체 워커와 큐, 실행·대기·취소 수, 모니터 상태를 읽는다. 상태 값 0, 1, 2, 3은 순서대로 실행 중, 배출 중, 취소 중, 정지이다.
- `runtime.queues`는 빈 인수로 큐별 용량과 처리 통계를 읽는다. 두 조회는 `inspect` 권한을 사용한다.
- `runtime.resize`는 `resize` 권한과 양수인 `max_workers`가 필요하다. 공백, 부호, 앞자리 0이 없는 십진수만 허용한다. 상한은 호스트 한도와 Core 용량 중 작은 값이다. 변경은 공유 런타임 전체에 영향을 미치며 마운트가 사라져도 유지된다.
- `process.inspect`는 `observe` 권한으로 선택한 프로세스 정보를 먼저 읽고 접근 가능한 컨트롤을 반환한다. 빈 인수를 사용한다.
- `process.act`는 `act` 권한, 동작 제공자와 직전에 읽은 컨트롤의 ID가 필요하다. 검토 화면에는 호스트가 확인한 대상과 역할, 이름, 동작을 전달한다. 모델이 PID나 네이티브 핸들을 지정할 수 없다.

저장 세션의 마운트 도구는 실행에 한정된 도구 목록에 등록한다. 검증 에이전트나 다른 세션, 후속 자동 실행, 원격 API에 활성 권한을 넘기지 않는다. 대화에 기록된 도구 결과는 다음 턴에서 다시 보일 수 있으므로 호스트가 노출할 이름과 결과를 제한한다. 신뢰할 수 없는 도구 출력을 정책으로 사용하지 않는다.

메모리 대화는 `waiting`과 단일 사용 티켓을 반환한다. 호스트가 `Resolve{ticket, true}`로 승인하거나 `Resolve{ticket, false}`로 거절한다. 승인 시 인수를 바꿀 수 없다. 대기 중 취소는 `Cancel`, 실행 중 취소는 `Start`의 중지 토큰, 유휴 상태의 기록 삭제는 `Reset`이다. 저장 세션에서는 엔진의 기존 [권한 요청](PermissionRequests.md) 절차를 쓴다.

기본 `max_steps`는 16이며 저장 세션에서는 `RunRequest::maxTurns`와 비교해 작은 값을 사용한다. `max_bytes` 기본값은 8 MiB이다. 메모리 대화에서는 누적 입력·호출·결과·응답을 합산한다. 보관할 기록 수는 `max_history`로 정하며 기본값은 256개이다. 저장 세션에서는 마운트 인수와 결과에 크기 한도를 적용하고 세션 자체의 문맥·미디어 예산을 별도로 적용한다. 워커 수 변경과 앱 조작은 예상 결과를 기록할 공간이 있는지 먼저 검사한다.

## 프로세스를 먼저 읽는 앱 조작

호스트가 고른 PID로 생성 시각과 실행 이름을 먼저 얻는다. 다음 예시는 마운트 생성 전의 설정이다.

```cpp
auto desktop = h::native_desktop();
auto process = desktop.probe(selectedPid);
if (!process)
    throw std::runtime_error("Process unavailable");
config.target = process->target;
config.desktop = std::move(desktop);
config.observe = h::Grant::allow;
config.act = h::Grant::ask;
```

- macOS에서는 `proc_pidinfo`로 식별한 뒤 접근성 API로 컨트롤을 조회하고 지원하는 요소에 `press` 또는 `raise`를 요청한다.
- Windows에서는 프로세스 생성 시각과 실행 이름을 확인하고 UI Automation의 `Invoke`를 사용한다.
- Linux에서는 `/proc/<pid>/stat`의 생성 틱과 스레드 수를 읽는다. 빌드에 GIO가 포함되고 접근성 버스를 사용할 수 있을 때 AT-SPI 동작을 요청한다.
- 네이티브 제공자가 없는 플랫폼에서는 조회가 `Fault::unavailable`로 끝난다. 앱 소유 명령이나 상태는 호스트가 `Desktop`에 `probe`, `controls`, `perform`을 주입해서 제공할 수 있다.
- 화면 캡처, 프로세스 메모리 덤프, 전역 키보드 수집은 수행하지 않는다. 접근성 권한이 없으면 관찰 가능한 프로세스 정보와 표면 상태만 반환한다. 다른 창이나 좌표 클릭으로 자동 전환하지 않는다.
- 최대 256개 컨트롤을 다룬다. 조회를 다시 시작하면 이전 ID가 만료된다. 읽기 실패나 한도 초과 결과의 ID는 사용할 수 없다. 동작 시 PID, 생성 표식, 이름과 컨트롤의 키·역할·이름·동작을 다시 확인한다. 실행 요청은 기존 관찰을 소진한다. 성공은 플랫폼의 요청 수락을 뜻하며, 작업 결과는 다시 조회해 확인한다.

자체 앱의 명령은 [호스트 바인딩](../example/host/src/Bindings.cpp)처럼 `iiAgentApplicationInterface`의 사용자와 객체·기능을 호스트가 고정하여 슬롯으로 연결할 수 있다. 앱 소유 스레드에서 실행해야 하는 명령은 `onOwner`로 전달하고 이벤트 루프를 구동한다. `iiComputerUse`와 Core의 터치 입력도 이 호스트 예제에서 선택적으로 변환한다. 이 두 앱 연동 SDK는 통합 라이브러리의 필수 의존성이 아니다.

## 입력과 미디어

`a::withInputs(request, inputs, videoFrames)`는 하나의 `RunRequest`에 입력 1~64개를 합친다. MIME 형식은 비어 있지 않은 최대 128바이트의 UTF-8 문자열이다. 데이터가 없는 항목은 거절한다. MIME과 텍스트 데이터에는 NUL 문자를 허용하지 않는다.

- `text`는 프롬프트에 추가한다. `structured`, `resource`, `pointer`, `keyboard`, `touch`, `runtime`, `application`은 종류·MIME·데이터를 담은 JSON으로 프롬프트에 추가한다. 리소스 경로를 자동으로 열거나 장치에 연결하지 않는다.
- `image`와 `audio`는 바이너리를 원본 그대로 보존할 수 있도록 Base64로 인코딩해 콘텐츠에 넣는다.
- `video`는 호스트가 제공한 디코더로 시간 정보가 있는 이미지 프레임을 만든다. 각 프레임에는 `type`이 `image`이고 `timestamp_ms`, `mimeType`, `data`가 있어야 한다. 엔진이 시간 순서, 허용 형식과 예산을 검사한다. 실제로 처리할 수 있는 모달리티는 선택한 모델에 달려 있다.
- 메모리 대화에서는 `Turn::history`가 입력 바이트를 그대로 보관한다. 모델 콜백과 슬롯에 전달되는 뷰는 호출 동안에만 유효하다.

## 플러그인

`RuntimeMount::execute(Slot)`은 유휴 상태에서 호스트의 도구 한 개를 등록한다. 최대 128개를 등록할 수 있다. 이름은 영문, 숫자, 밑줄, 마침표, 하이픈을 사용한 1~96바이트 문자열이다. 설명은 1~2048바이트의 UTF-8 문자열이다. 중복이나 예약 범위 `runtime.`, `process.`를 거절한다. `Remove{name}`으로 등록을 해제한다.

- `Access::none`은 인수와 취소 토큰만 제공한다. `read`와 `control`은 슬롯 권한, 마운트의 `inspect` 권한을 모두 확인한 후 Core 통계 사본을 제공한다.
- `control`은 `Reply::workers`로 워커 수 변경을 제안할 수 있다. 원래 플러그인의 이름과 요청 수를 표시하고 `runtime.resize` 검사를 별도로 수행한다. 마운트와 엔진의 허용 범위를 벗어나면 변경하지 않는다. 제안을 처리할 때 플러그인을 다시 호출하지 않는다.
- [Core 플러그인 어댑터](../src/Agent/Harness/CorePlugin.h)의 `core_slot`은 호스트가 검증하고 로드한 `ii::plugin::Plugin`의 소유권을 받는다. `ii_sdk_plugin_v1`의 연산 번호는 `0x49414801`이다. Core CBOR 요청은 `(argument, counters)`, 응답은 `(success, text, optional workers)`이다. 응답 버퍼 상한은 65,536바이트이다. [플러그인 예제](../tests/harness/Plugin.cpp)에 메모리 반환 규칙이 있다.
- 슬롯은 Core 객체 포인터와 사용자 인증 정보를 전달하지 않는다. 같은 프로세스에 로드된 네이티브 코드에는 별도의 격리 경계가 없으므로 호스트가 신뢰하는 모듈만 로드한다.

[McpMount, SkillMount, InstructionMount, MountPort](../src/Agent/Harness/Extensions.h)는 연결 규격만 정의한다. 이 경로에서는 위치 문자열을 열거나 서버·스킬·지침을 탐색하거나 실행하지 않는다. 기존 에이전트가 별도 설정으로 제공하던 MCP와 스킬 기능은 유지된다.

## Python

설치한 모듈의 `lib/iiMultimodalAgent/python`을 같은 Python 버전의 검색 경로에 둔다. Python `Host`가 Core와 이벤트 루프 스레드를 소유한다. 아래 함수에는 서로 분리된 세션 저장소 경로와 기존 작업 디렉터리의 절대 경로를 전달한다. 예시 수치는 자동 시험용이다.

```python
import iiMultimodalAgent as agent

def read_workers(sessions, workspace):
    host = agent.Host(workers=1, capacity=8)
    mount = agent.RuntimeMount(host, inspect=agent.Grant.allow)

    def plan(turn):
        last = turn["messages"][-1]
        if last["role"] == "tool":
            return agent.Answer(last["text"])
        return agent.Call("runtime.inspect", "")

    engine = agent.Engine(
        sessions, workspace, "offline", plan,
        value_unit="test",
        estimates={"run": (10, 1, 0, .99), "runtime.inspect": (10, 1, 0, .99)},
        approve=lambda review: review["name"] == "runtime.inspect",
    )
    batch = agent.Start([agent.Input(agent.Kind.text, "text/plain", b"Read workers")])
    return engine.execute(batch, mount)
```

- `Engine.execute`가 반환하는 `session_id`로 같은 모델과 작업 공간의 대화를 재개할 수 있다. 필요한 마운트를 다시 전달한다. Python의 `plan`은 `Answer` 또는 `Call`을 반환한다. `approve`에는 호스트가 결정한 호출 설명이 전달된다.
- 영상은 `execute(..., video_frames=decoder)`로 변환한다. `decoder(mime, data)`가 `(밀리초, 이미지 MIME, bytes)` 튜플을 시간순으로 반환한다.
- 메모리 대화에서는 `RuntimeMount(host, plan, ...)`과 `execute(Start(...))`를 쓴다. 이 콜백에는 `messages` 대신 `history`가 제공된다. 반환 상태는 `Status` 열거형이다. [Python 자동 시험](../tests/harness/PythonTests.py)에서 세션 재개, 승인 티켓, 취소와 권한 회수를 확인할 수 있다.

Qt 6.8.3 기반 빌드에서 `QCoreApplication`이 없는 Python 호스트는 첫 저장 세션 생성 시 TLS 플러그인 초기화와 관련된 `QObject::connect` 경고를 출력할 수 있다. 이 바인딩의 웹 도구는 비활성 상태이다. 라이브러리가 호스트의 Qt 애플리케이션 객체를 만들거나 전역 로그 설정을 변경하지 않는다.

## 이전 코드의 호환 경로

- 새 코드는 `#include <iiMultimodalAgent>`와 `iiMultimodalAgent::agent::RuntimeMount`를 사용한다. 이전 `#include <iiAgentHarness>`, 개별 공개 헤더 네 개, `ii::harness::Harness`와 `iiAgentHarness::iiAgentHarness`는 통합 대상에 연결된다.
- `find_package(iiAgentHarness 0.1 CONFIG REQUIRED)`는 통합 설치본에서 호환 설정만 읽는다. 이전 별도 설치본을 가리키는 `iiAgentHarness_DIR` 또는 CMake 캐시가 있으면 통합 설치본의 `lib/cmake/iiAgentHarness`로 변경하고 다시 빌드한다. 별도 라이브러리를 링크한 기존 바이너리의 호환성을 보장하지 않는다.
- Python의 `import iiAgentHarness`는 통합 모듈의 공개 객체를 재사용한다. 이전 설치 경로를 검색 경로 맨 앞에 두지 않는다. 이전 모듈과 통합 모듈을 동시에 배포할 필요가 없다.
- 네이티브 관찰과 Linux 접근성은 `IIMULTIMODALAGENT_NATIVE_DESKTOP` 및 `IIMULTIMODALAGENT_ATSPI`로 선택한다. `IIMULTIMODALAGENT_NATIVE_SURFACE`는 빌드 시 네이티브 컨트롤 제공자가 포함되었는지 표시한다. 실제 접근 권한은 별도로 확인한다.
- 직접 CMake를 구성할 때 `IIMULTIMODALAGENT_BUILD_PYTHON`과 `IIMULTIMODALAGENT_BUILD_EXAMPLE`은 기본적으로 꺼져 있다. 표준 설치 스크립트는 두 옵션을 켜며 Python 바인딩은 환경 변수로 끌 수 있다.
- 기존 모듈의 라이선스는 루트 [LICENSE](../LICENSE)에 있다. 병합한 [하네스 원본 라이선스](../resources/agent/licenses/iiAgentHarness-LICENSE)와 [pybind11 라이선스](../resources/agent/licenses/pybind11-LICENSE)를 별도로 보존한다.

## 참고한 설계

[Claude Agent SDK](https://code.claude.com/docs/en/agent-sdk/overview)의 도구 실행과 세션·승인 흐름 및 [OpenAI Agents SDK](https://openai.github.io/openai-agents-python/)의 실행기와 세션·검증 경계를 참고했다. [Claude Code](https://github.com/anthropics/claude-code)와 [Codex](https://github.com/openai/codex)는 호스트 도구와 대화 상호작용의 참조 프로젝트이다. 두 CLI나 외부 에이전트 SDK의 설치는 필요하지 않다.

현재 확인한 동작과 플랫폼별 한계는 [통합 검증 기록](RuntimeVerification.md)에 있다.

---
작성: Codex (GPT-6) · 2026-12-30 16:40 KST

## 작성·변경 기록

- 작성: Codex | 2026-12-30T16:40:32+09:00 | 통합 세션과 마운트의 수명·호스트 권한·언어별 사용법 정리.
