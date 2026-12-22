# Fmvst-Piano — 단일 음색 피아노 합성 엔진 (고도화)

원본 [Fmvst](https://github.com/udjd2772/Fmvst)의 피아노 합성 엔진을 **단일 음색(Concert Grand 계열)** 전용으로 분리·고도화한 소스입니다.  
오디오 샘플은 포함하지 않으며, 실제 그랜드 피아노 녹음에서 측정한 배음·비조화성·2단계 감쇠·타건 소음 수치로 실시간 합성합니다.

> **음색 데이터는 교체 가능**하도록 설계했습니다.  
> 나중에 GitHub에서 작업한 실측 분석 데이터를 `src/data/PianoData.h`에 넣으면 그대로 적용됩니다.

---

## 엔진 고도화 요약 (원본 대비)

| 항목 | 원본 | 고도화 |
|------|------|--------|
| 음색 수 | Concert / Bright / CP-80 3종 | **단일 음색** (데이터만 교체) |
| 데이터 접근 | 직접 배열 접근 + 분기 | `DataInterface` / `PianoModel` 로 추상화 |
| 사운드보드 | 8 모드 | **10 모드**, 주파수·감쇠 재조정 |
| 댐퍼 | 2단계(저/고) | **3단계 주파수 의존** 감쇠 |
| 소프트 페달 | 없음 | **CC67 대응** (레벨↓ + 유니즌 폭↑) |
| 서스테인 | 기본 | 명시적 `setSustain` + 공명 연동 |
| 공명 현 | 64현 | **72현**, T60 스케일 개선 |
| 어택 | 고정 식 | 벨로시티·음역대 연동 미세 조정 |
| 유니즌 | 3현 | 소프트 페달 시 약간 더 넓게 |
| 포타멘토 | 있음 | 유지 (glide 비율 적용 개선) |

핵심은 **음색(데이터)이 아니라 합성 엔진 자체**입니다.  
측정 데이터가 바뀌어도 엔진 코드는 그대로 동작하도록 인터페이스를 분리했습니다.

---

## 디렉터리 구조

```
Fmvst-Piano/
├── .github/workflows/build.yml   # Linux/Windows/macOS CI + 릴리스
├── .gitignore
├── CMakeLists.txt
├── RELEASE.md               # 릴리스 노트 (첫 줄 = 태그)
├── demo.cpp                 # 짧은 곡 → piano.wav
├── README.md
├── src/
│   ├── engine/
│   │   ├── Piano.h          # 편의 헤더
│   │   ├── PianoVoice.h     # 핵심 보이스 (고도화)
│   │   ├── Sympathetic.h    # 열린 현 공명
│   │   ├── PianoTone.h      # brightness/warmth/resonance/space
│   │   └── DataInterface.h  # 측정 데이터 접근 계층
│   ├── data/
│   │   └── PianoData.h      # ★ 실측 수치 (여기만 교체하면 됨)
│   └── dsp/
│       ├── Simd.h           # SSE/NEON/fallback
│       └── Effects.h        # Reverb, Chorus, Echo
└── tools/
    ├── analyze_piano.py     # 녹음 → PianoData.h 생성
    ├── blend_piano.py
    ├── compare_piano.py
    └── ...
```

---

## CI (GitHub Actions)

`.github/workflows/build.yml` 포함:

- **Linux / Windows / macOS** 에서 빌드 + `piano_demo` 실행
- 소스 릴리스는 `workflow_dispatch` 로 수동 실행할 때만 생성
- PR / `workflow_dispatch` 지원

## 빌드 · 테스트 · 실행

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/piano_demo          # piano.wav 생성
```

`piano_engine_tests` 는 MIDI 입력 범위, 음색 데이터 보간, 보이스 수명주기,
공명 및 이펙트 출력의 유한성 등을 확인하는 경량 회귀 테스트입니다.
GitHub Actions에서도 Linux / Windows / macOS 빌드마다 테스트를 실행합니다.

코드에서 사용 예:

```cpp
#include "src/engine/Piano.h"
using namespace fmvst;

PianoVoice v;
v.prepare(48000);
PianoTone tone;                         // 0..1 컨트롤
v.start(/*ch*/0, /*note*/60, /*vel*/90, tone, /*stamp*/1);
// soft pedal: v.start(0, 60, 90, tone, 1, /*soft*/0.7f);

float L[32]={}, R[32]={};
v.render(L, R, 32);
v.release();                            // 건반 뗌
v.setSustain(true);                     // 댐퍼 페달
```

`Sympathetic::process` + `Reverb`를 뒤에 걸면 본 프로그램과 같은 구성이 됩니다 (`demo.cpp` 참고).

---

## 실측 데이터 적용 방법

1. 원본 녹음(Salamander 등)을 준비한다.
2. `tools/analyze_piano.py` 로 분석 → `PianoData.h` 생성.
3. 생성된 파일을 `src/data/PianoData.h` 에 **덮어쓴다**.
4. 재빌드.

`DataInterface.h` 의 `PianoModel` 이 `pianodata::` 네임스페이스의 상수·배열만 읽으므로,  
분석 스크립트가 같은 형식(`kKeys`, `kLayers`, `kPartials`, `kNoiseBands`, `Note`, `Partial` …)을 지키면 엔진 수정 없이 바로 적용됩니다.

현재 들어 있는 `PianoData.h` 는  
**Salamander Grand Piano v3 (Alexander Holm, CC BY 3.0)** 측정값입니다.  
오디오는 포함하지 않으며, 배포 시 출처 표기를 유지하세요.

---

## 라이선스 / 출처

- 엔진 코드: 원본 Fmvst 기반 (이 패키지에서 단일 음색·고도화 작업)
- 측정 데이터: Salamander Grand Piano v3, Alexander Holm, CC BY 3.0  
  (자세한 목록은 원본 저장소 `tools/SOURCES.md` 참고)
- JUCE를 쓰지 않는 순수 C++17 헤더 위주이므로, 원하는 플러그인 프레임워크에 쉽게 붙일 수 있습니다.

---

## 남은 개발 포인트 (제안)

- 새로운 실측 데이터 파이프라인 (더 많은 키/벨로시티 레이어)
- 댐퍼 노이즈 / 페달 쿵 소리 실측 적용
- 더블 에스케이프먼트 / 리피티션 모델링
- MPE / 폴리 애프터터치 연동
- VST3 / CLAP 래퍼

GitHub에 푸시해서 계속 개발하시면 됩니다.
