# Fmvst-Piano — 단일 음색 피아노 합성 엔진 (고도화)

원본 [Fmvst](https://github.com/udjd2772/Fmvst)의 피아노 합성 엔진을 **단일 음색(Concert Grand 계열)** 전용으로 분리·고도화한 소스입니다. 오디오 샘플은 포함하지 않으며, 실제 그랜드 피아노 녹음에서 측정한 배음·비조화성·감쇠·타건 소음 수치로 실시간 합성합니다.

> 음색 데이터는 교체할 수 있습니다. CMake가 `src/data/encoded/`의 Base64 조각을 빌드 폴더에서 ZIP으로 복원한 뒤 자동 압축 해제합니다.

## 주요 구성

- 단일 피아노 음색 모델과 `DataInterface` 데이터 추상화
- 배음 합성, 3현 유니즌, 주파수 의존 감쇠, 해머 노이즈, 사운드보드 모드
- 72현 공명 모델과 Chorus / Echo / Reverb DSP
- C++17 + CMake 기반 독립 데모 및 CTest 회귀 테스트
- GitHub Actions에서 Linux / Windows / macOS 빌드·테스트

## 디렉터리

```text
Fmvst-Piano/
├── .github/workflows/build.yml
├── CMakeLists.txt
├── demo.cpp
├── RELEASE.md
├── src/
│   ├── data/encoded/{manifest.txt,*.b64}
│   ├── dsp/{Effects.h,Simd.h}
│   └── engine/{DataInterface.h,Piano.h,PianoTone.h,PianoVoice.h,Sympathetic.h}
├── tests/engine_smoke.cpp
└── tools/                    # 측정 데이터 분석·패키징 도구
```

## 빌드 / 테스트 / 데모

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/piano_demo             # piano.wav 생성
```

`piano_engine_tests`는 MIDI 입력 범위, 음색 데이터 보간, 보이스 수명주기, 공명 및 이펙트 출력의 유한성을 검사합니다. `piano_data_restore_smoke`는 작은 테스트 아카이브를 manifest 조각에서 정상 복원하는지 확인합니다.

## 측정 데이터 갱신

Salamander Grand Piano v3 녹음 분석을 변경하려면 `tools/analyze_piano.py`로 측정 헤더와 분할 include 파일을 생성한 뒤 `python3 tools/package_piano_data.py`를 실행합니다. 생성된 Base64 조각과 `src/data/encoded/manifest.txt`를 함께 커밋하면 CMake가 빌드 때 ZIP을 복원합니다. manifest는 조각의 개수와 순서를 기록하므로 데이터 크기가 바뀌어도 복원 스크립트를 수정할 필요가 없습니다.

현재 포함된 데이터는 업로드된 프로젝트의 설명에 따라 **Salamander Grand Piano v3 (Alexander Holm, CC BY 3.0)** 측정 데이터로 표기되어 있습니다. 배포 시 해당 출처 표기를 유지하세요.

## CI / Release

일반 push와 PR에서는 플랫폼별 빌드·테스트를 실행합니다. GitHub Release 생성은 `workflow_dispatch` 수동 실행에만 연결되어 있어 일반 개발 푸시가 자동으로 공개 릴리스를 만들지 않습니다.

## 라이선스 주의

엔진이 기반한 [원본 Fmvst 저장소](https://github.com/udjd2772/Fmvst)는 현재 이 프로젝트를 가져올 때 별도 라이선스 확인이 필요합니다. 권리자와 이용 조건을 확인하기 전에는 원본 엔진의 재배포 권한이 확정되었다고 간주하지 마세요.
