# sofia-host

Sofia 언어의 **호스트**(Sofia 프로그램을 특정 환경에서 실행하게 해 주는 모듈)를 한 저장소에서 관리합니다.
각 호스트는 `hosts/<id>/` 폴더 하나이고, 그 폴더가 곧 **IDE 플러그인 패키지**입니다
(`sofia-plugin.json` + IDE 플러그인 코드 + 런타임 + 예제 + 문서 + 시험).
`sofia-ide`의 호스트 보기는 이 저장소의 [`catalog.json`](catalog.json)을 읽어 받을 수 있는 호스트를 보이고, 사용자가 고른 것을 릴리스에서 내려받아 설치합니다.

| 호스트 | 폴더 | 설명 |
|---|---|---|
| pixel | `hosts/pixel/` | 2D 픽셀 게임(640x480, SDL3, CPU 렌더링) |
| rp2040 | `hosts/rp2040/` | Raspberry Pi Pico(RP2040) MCU 보드 호스트 (USB CDC 업로드, Pin/Adc/Pwm, UF2 펌웨어 포함) |
| arduino | (예정) | |

## 구조

```
sofia-host/
  sofia-plugins.json      { "dir": "hosts" }: 이 저장소가 패키지 모음(컬렉션)이고 패키지는 hosts/ 안에 있다는 표시
  hosts/
    <id>/                 한 호스트 = 한 플러그인 패키지
      sofia-plugin.json   패키지 매니페스트(id, name, version, main, hosts, libs)
      ide/                IDE 플러그인: app/(메인 프로세스·화면 쪽 코드), core/(호스트 정의, 완성 목록, test/ Node 시험)
      ...                 런타임(실행 도구, 실행 파일 빌드), 예제, 문서, 런타임 시험
```

호스트는 언어 저장소 [sofia-script](https://github.com/salesiopark/sofia-script)를 씁니다. 개발할 때는 두 저장소를 같은 폴더에 나란히 둡니다
(`Sofia/sofia-script`, `Sofia/sofia-host`, 그리고 IDE `Sofia/sofia-ide`).

sofia-ide는 저장소 이름을 모른다. Sofia 폴더에서 이 폴더를 만나면 `sofia-plugins.json`을 보고 `hosts/` 안의 패키지들을 찾고,
`--plugin-dir=<이 폴더>`로 줘도 같다.

## 시험

| 명령(`hosts/pixel/`에서) | 시험 |
|---|---|
| `python tests.py` | pixel 런타임 546개 |
| `node --test ide/core/test` | IDE 플러그인 61개 (sofia-ide가 Sofia 폴더에 있어야 한다; 다른 자리면 `SOFIA_IDE_DIR`) |
| `node ../../../sofia-ide/node_modules/electron/cli.js ide/tools/selftest.js --selftest` | IDE 자동 시험 35개: 플러그인 없는 sofia-ide에 pixel을 설치한 상태로(창은 보이지 않는다) |

## 이 폴더가 놓일 수 있는 곳

호스트의 코드는 자기 폴더의 위치를 추측하지 않습니다. Sofia 코어의 위치는 환경변수 `SOFIA_SCRIPT_DIR`(IDE가 실행할 때 넣어 줌)이나
위쪽 폴더의 `sofia-script/`에서 찾으므로, 개발 폴더(`Sofia/sofia-host/hosts/pixel`)에서도,
설치한 폴더(`<설정 폴더>/plugins/pixel`)에서도 같은 코드가 동작합니다.

## 릴리스

호스트마다 따로 릴리스합니다(태그 `<id>-v<버전>`, 예: `pixel-v0.1.0`). 받을 파일은 [Releases](https://github.com/salesiopark/sofia-host/releases)에 있습니다.

| 파일 | 내용 |
|---|---|
| `<id>-<버전>-win-x64.zip` | 플러그인 패키지 하나. 맨 위 폴더가 `<id>/`이고, 빌드한 런타임(`build/`)과 라이선스가 들어 있다. 시험·C 소스·설계 노트는 뺐다 |
| `SHA256SUMS.txt` | zip의 SHA-256 |
| [`catalog.json`](catalog.json) (이 저장소) | 받을 수 있는 패키지 목록: `id`, `name`, `version`, `description`, `platform`, `requires`(빌드하고 시험한 sofia-script 버전), `url`, `sha256`, `size`. sofia-ide가 이 파일을 읽어 호스트 보기에 보이고 받는다. `url`은 이 저장소의 `releases/download/` 아래여야 하고, 받은 파일은 `size`와 `sha256`으로 확인하며, zip 안에는 `id` 이름의 폴더 하나만 있어야 한다. 이 파일을 main에 올리면 IDE에 바로 보인다 |

만들기: `python tools/make_release.py <id>` → `dist/`에 zip과 `SHA256SUMS.txt`, `catalog.json`의 그 항목을 고친다.
- 무엇을 뺄지와 빌드 명령은 호스트의 `release.json`에 있다.
- 커밋하지 않은 변경이 있거나, 옆의 sofia-script가 자기 태그와 다르면 멈춘다.
- 그다음 `catalog.json`을 커밋하고, 태그를 붙이고, 그 태그로 GitHub 릴리스를 만들어 zip과 `SHA256SUMS.txt`를 올린다.

## 라이선스

[MIT](LICENSE). 함께 든 제3자 파일은 각자의 라이선스를 따릅니다.

| 파일 | 출처 | 라이선스 |
|---|---|---|
| `hosts/pixel/dr_mp3.h` | dr_libs (David Reid) | 퍼블릭 도메인 또는 MIT-0 (파일 끝) |
| `hosts/pixel/stb_truetype.h` | stb (Sean Barrett) | MIT 또는 퍼블릭 도메인 (파일 끝) |
| `hosts/pixel/px_galmuri.c`, 시험·예제의 `galmuri*.ttf` | [Galmuri](https://github.com/quiple/galmuri) 글꼴 (이민서) | SIL OFL 1.1 (`hosts/pixel/fonts/Galmuri-OFL.txt`, 각 폴더의 OFL 파일) |
| SDL3, Box2D | 빌드할 때 `build.py`가 공식 릴리스를 받아 SHA-256을 확인함 (저장소에는 없음) | zlib, MIT |
