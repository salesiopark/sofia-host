# sofia-host

Sofia 언어 **공식 호스트 플러그인 레지스트리** 저장소입니다.
`sofia-ide`의 호스트 보기는 이 저장소의 [`catalog.json`](catalog.json)을 읽어 설치 가능한 호스트 목록과 무결성 정보(크기·SHA-256)를 확인하고, 각 호스트 저장소의 GitHub Releases에서 패키지를 내려받아 설치합니다.

## 공식 호스트 저장소

| 호스트 (`id`) | 저장소 | 설명 |
|---|---|---|
| `pixel` | [sofia-host-pixel](https://github.com/salesiopark/sofia-host-pixel) | 2D 픽셀 게임 호스트 (640×480, SDL3, Box2D, 도트·Shape·복합개체 편집기) |
| `rp2040` | [sofia-host-arduino](https://github.com/salesiopark/sofia-host-arduino) (`hosts/rp2040/`) | Raspberry Pi Pico(RP2040) MCU 보드 호스트 (USB CDC 업로드, `Pin`·`Adc`·`Pwm`, 사전 빌드 `.uf2`) |

## 로컬 개발 폴더 구조

언어 코어([sofia-script](https://github.com/salesiopark/sofia-script)), IDE([sofia-ide](https://github.com/salesiopark/sofia-ide)), 그리고 필요한 호스트 저장소를 한 폴더(`Sofia/`) 아래에 나란히 둡니다:

```
Sofia/
  sofia-script/          언어 코어 (AST 인터프리터, 바이트코드 컴파일러, C VM)
  sofia-ide/             코어 IDE (옆 폴더의 플러그인 패키지와 컬렉션을 자동 발견)
  sofia-host/            공식 호스트 레지스트리 (catalog.json, tools/make_release.py)
  sofia-host-pixel/      단일 호스트 패키지 저장소 (루트에 sofia-plugin.json)
  sofia-host-arduino/    MCU 보드 호스트 컬렉션 저장소 (sofia-plugins.json + hosts/rp2040/)
```

`sofia-ide`는 저장소 이름을 추측하지 않고, 옆 폴더의 `sofia-plugin.json`(단일 패키지) 또는 `sofia-plugins.json`(컬렉션)을 자동으로 찾아 "이 PC의 호스트"에 표시합니다.

## 릴리스 등록 (`catalog.json`)

각 호스트 패키지 폴더에는 `sofia-plugin.json`과 `release.json`(`"repo": "salesiopark/sofia-host-..."`)이 있습니다.

```
python tools/make_release.py ../sofia-host-pixel
python tools/make_release.py ../sofia-host-arduino/hosts/rp2040
```

1. 패키지 폴더에 커밋되지 않은 변경이 없는지, 옆 `sofia-script`가 선언된 태그와 일치하는지 확인합니다.
2. 임시 폴더에서 런타임을 새로 빌드해 `dist/<id>-v<버전>/<id>-<버전>-<플랫폼>.zip`과 `SHA256SUMS.txt`를 만듭니다.
3. 이 저장소의 [`catalog.json`](catalog.json) 항목(`url`, `sha256`, `size`, `requires`)을 갱신합니다.
4. 호스트 저장소에 `<id>-v<버전>` 태그와 GitHub Release를 만들어 zip과 `SHA256SUMS.txt`를 올린 뒤, 이 저장소의 `catalog.json`을 `main`에 푸시하면 `sofia-ide`에 바로 반영됩니다.

## 라이선스

[MIT](LICENSE). 각 호스트 패키지에 포함된 제3자 라이브러리의 라이선스는 해당 호스트 저장소의 `README.md`를 따릅니다.
