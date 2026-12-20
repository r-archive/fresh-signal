# FRESH SIGNAL · ESP32 v3

공용 냉장고의 보관통에 남은 보관 기간과 나눔 여부를 표시하고 등록 카드로 잠금을 제어하는 팀 프로젝트입니다. 잎의 각도와 RGB LED가 상태를 보여 줍니다. 표시 기준은 사용자가 입력한 보관 기간입니다.

| 상태 | LED | 잎 서보 설정 |
|---|---|---|
| 신선 | 초록 | 55° |
| 주의 | 노랑 | 90° |
| 만료 | 빨강 | 10° |
| 나눔 | 파랑 | 나눔 중 잠금 해제 |

**[전체 프로젝트 ZIP 다운로드](./FRESH_SIGNAL_v3.zip)** · [펌웨어](./fresh_signal_v3.ino) · [웹앱 소스](./index.html)

저장소 상단의 파일은 코드 열람용입니다. 실행하려면 FRESH_SIGNAL_v3.zip을 풀어 data/assets 폴더와 함께 사용하세요.

## 구성과 실행
1. Arduino IDE에서 ESP32 Dev Module을 선택하고 MFRC522, DHT sensor library, Adafruit Unified Sensor, ESP32Servo를 설치합니다.
2. fresh_signal_v3 폴더에서 secrets.example.h를 secrets.h로 복사합니다. AP_PASS에는 새 Wi-Fi 암호(8~63자 ASCII), CARD_UID에는 카드 UID(대문자 16진수, 바이트 사이 공백)를 입력합니다. secrets.h는 공개하지 마세요.
3. fresh_signal_v3.ino를 열어 배선과 서보 각도를 확인합니다. LittleFS 공간이 충분한 파티션을 선택하고 스케치를 업로드합니다. 같은 파티션 설정으로 data 폴더를 LittleFS에 별도 업로드합니다.
4. 시리얼 모니터(115200)에서 주소를 확인합니다. 휴대폰을 FRESH_SIGNAL Wi-Fi에 연결하고 출력된 HTTP 주소를 엽니다. /dev에서 상태를 받고 /cmd로 명령을 보냅니다. 인증 없는 시연용 제어 경로이므로 외부 인터넷에 노출하지 마세요.

## 버전 기록
발표 자료의 BLE·30초 설명과 달리 첨부 v3 스케치 기본값은 Wi-Fi, USE_BLE 0, 자동 잠금 및 카드·버튼 연동 10초입니다. 잎 각도도 코드 상수를 따랐습니다. 웹앱 HTML은 팀 플래시 이미지의 LittleFS에서 추출해 연결 화면에 소스 링크를 추가했습니다. 화면 리소스는 앱 v2 ZIP에서 가져와 일부 사진이 시연본과 다를 수 있습니다. 실제 보드 빌드 및 작동은 재검증하지 않았습니다.


![팀 배선 참고도](wiring.webp)
