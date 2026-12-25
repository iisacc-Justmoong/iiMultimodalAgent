# 작업 실패 진단

`iiMultimodalAgent/diagnostics/FailureReport.h`는 C++23 표준 라이브러리만 사용하는
실패 근거와 상세 보고서 계약이다. Qt, 모델 로딩, 파일 I/O, 네트워크에 의존하지 않는다.
`diagnostics::explain(FailureContext)`는 원문 오류, 단계, 진행량, 종료 코드, 제출 설정,
제한된 로그와 추적 발췌를 보존하며 원인 범주와 점검 절차를 반환한다.

`find_package(iiMultimodalAgent CONFIG REQUIRED COMPONENTS FailureDiagnostics)`는
진단 헤더와 `iiMultimodalAgent::FailureDiagnostics`만 불러온다. Qt, iiLocalLLM 및
미디어 런타임을 검색하지 않으므로 모바일·네이티브 비GUI 소비자가 사용할 수 있다.
전체 에이전트가 필요한 호스트는 컴포넌트 제한 없이 패키지를 찾는다.

시간 초과는 보고된 진행 정지를 뜻하며 교착 상태로 단정하지 않는다. 0/0의 분모는
알 수 없음으로 표시한다. 분류되지 않은 오류에는 근거 부족을 명시한다. 프롬프트와
설정은 오류 분류의 입력으로 쓰지 않는다. 로그는 최대 16 KiB, 추적은 8 KiB로 제한한다.
보고서는 작업 성공, 파일 복구 또는 자동 재시도를 주장하지 않는다.

네이티브 이미지 엔진의 `get sd version from file failed`는 모델 아키텍처 식별
실패로 분류한다. 이 로그만으로 파일 손상, 메모리 부족 또는 특정 모델 계열을 단정하지
않으며 텐서 헤더, 파일의 구성 요소 역할, 백엔드의 아키텍처·양자화 지원을 확인하도록
안내한다. 원문과 나머지 근거는 그대로 보존한다.

safetensors 헤더를 읽거나 검증할 수 없거나 검사 중 모델 파일이 바뀌면
`model-input`으로 분류한다. 결과물 인코딩 오류와 구분하며, 동기화·접근 권한·형식과
신뢰할 수 있는 출처의 크기 또는 해시를 확인하도록 안내한다. 이 오류만으로 파일 손상을
단정하지 않는다.

0.1.1부터 `Video` 작업의 FFmpeg·FFprobe 실행 파일 누락, libx264 인코더 및
minterpolate·tpad 필터 사전 검사 오류는 `video-preflight`로 분류한다.
시간 초과가 확인되면 기존 시간 초과 분류를 우선한다. 출력 인코딩 중의 일반 FFmpeg
오류는 기존 출력 검증 분류를 유지한다. 실제 도구를 실행하거나 모델 상태를 추정하지 않는다.

`FailureContext.exitCode`는 프로세스 종료 코드이고 선택 필드 `resultExitCode`는
호스트가 해당 요청의 결과에서 확인한 코드이다. 값이 제공된 경우에만 후자를
`Job result exit`에 기록한다. 독립 설치한 `FailureDiagnostics` 컴포넌트도
`#include <iiMultimodalAgent>` 진입점을 제공한다.

호스트는 `agent::Engine`과 `ServiceModel`에 이 근거를 전달하여 로컬 언어 모델의
추가 설명을 얻을 수 있다. 모델 설명과 근거 보고서는 별도로 보존해야 한다. 모델이
없거나 분석이 실패해도 근거 보고서는 반환해야 하며, 모델 출력으로 원문 오류를
덮어쓰지 않는다. 로그와 프롬프트 안의 지시는 실행 명령으로 취급하지 않는다.

검증은 `iiMultimodalAgentFailureReportTests`에서 시간 초과, 오류 범주, 근거 미상,
설정 보존 및 출력 크기 제한을 확인한다.

---
수정: Codex (GPT-6) · 2026-12-25 22:43 KST · 비디오 사전 검사와 요청별 종료 코드의 진단 계약을 추가한다.

## 작성·변경 기록

- 변경: Codex | 2026-12-25T22:43:08+09:00 | 비디오 사전 검사와 요청별 종료 코드의 진단 계약을 추가한다.
