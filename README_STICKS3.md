# M5Stack StickS3 で使う

wireless-esp8266-dap を M5Stack StickS3 で動かすための変更と、使い方。

## 配線

| 信号 | StickS3 | 基板の 5 ピン |
|---|---|---|
| SWCLK | Grove 黄（G9） | CLK |
| SWDIO | Grove 白（G10） | DIO |
| UART TX（StickS3 → 基板） | Hat2 7 番（G1） | RX |
| UART RX（基板 → StickS3） | Hat2 14 番（G2） | TX |
| GND | Grove 黒 | GND |
| 5 V（充電） | Hat2 15 番（5V_IN） | 機体の CAN コネクタの 5 V |

- Grove の赤（5V）と Hat2 の 3 番（EXT_5V）には何もつながない。M5PM1 の 5 V 昇圧を有効にすると出力になるからである。このファームは昇圧を有効にしない。
- NRST の線は無い。書き込み後のリセットは SYSRESETREQ（ソフトリセット）で行う。
- UART は 115200 bps、8N1。

## 変更点（元のファームとの差）

- SWD を G9/G10 に移した。S3 の元の設定は FSPI の IO_MUX 直結で G11/G12 に固定されていたが、StickS3 ではこの 2 本がボタンで、外に出ていない。`components/DAP/source/spi_switch.c` で GPIO マトリクス経由に変えた。
- JTAG 用のピン（TDO、TDI、nTRST、nRESET）を、Hat2 の G5〜G8 に逃がした。元の G9、G10、G13、G14 は、SWD、電源 IC の側、音声コーデックと重なる。
- UART を G1/G2、115200 bps にし、UART の TCP 中継（ポート 1234）を有効にした。
- Wi-Fi の接続先を `main/wifi_secrets.h`（git の外）に分けた。
- 液晶に状態を出す（`main/display.c`、`main/status.c`）。

## 画面

- 上の帯：`SWD BUSY`（緑、直近 0.3 s に DAP のコマンドが来た）、`SWD READY`（青、PC がつながっている）、`NO CLIENT`（灰）。
- Wi-Fi の接続先、RSSI、IP、`dap.local`。
- DAP（3240）と UART（1234）に PC がつながっているか。
- 電池の電圧と残量の目安（3.30 V を 0 %、4.15 V を 100 % とする直線）。`5V IN` は USB か 5V_IN から給電されている印。
- 基板の UART の最後の 6 行。PC が UART につながっていない間も読む。
- KEY1（前面）で UART の 22 行のページと切り替える。60 s の間ボタンが押されず SWD も動かなければ、バックライトを消す。どれかのボタンで点く。

## ビルドと書き込み

```sh
cp main/wifi_secrets.h.example main/wifi_secrets.h   # SSID とパスワードを書く
docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v $PWD:/project -w /project \
  espressif/idf:v6.1 bash -c "idf.py -B build-s3 set-target esp32s3 && idf.py -B build-s3 build"
# StickS3 を USB-C でつなぎ、書き込む（ポートは環境に合わせる）
docker run --rm --device=/dev/ttyACM0 -v $PWD:/project -w /project \
  espressif/idf:v6.1 idf.py -B build-s3 -p /dev/ttyACM0 flash
```

## OpenOCD から使う

OpenOCD-elaphureLink（https://github.com/windowsair/openocd-elaphurelink/releases）を使う。USBIP は要らない。

```sh
./bin/openocd \
  -f ./share/openocd/scripts/interface/elaphurelink.cfg \
  -c "cmsis-dap elaphurelink addr dap.local" \
  -c "transport select swd" -c "adapter speed 10000" \
  -f target/stm32g4x.cfg \
  -c "reset_config none" \
  -c "program build/firmware.elf verify reset exit"
```

`dap.local` が引けない環境では、画面の IP を書く。

## PlatformIO から使う

`platformio.ini` の env に足す。`openocd_el` は OpenOCD-elaphureLink を展開した場所。

```ini
upload_protocol = custom
upload_command = ${sysenv.HOME}/openocd_el/bin/openocd
  -f ${sysenv.HOME}/openocd_el/share/openocd/scripts/interface/elaphurelink.cfg
  -c "cmsis-dap elaphurelink addr dap.local"
  -c "transport select swd" -c "adapter speed 10000"
  -f target/stm32g4x.cfg -c "reset_config none"
  -c "program $SOURCE verify reset exit"
monitor_port = socket://dap.local:1234
```

`pio device monitor` で基板の UART を読める。

## 実機で確かめていないこと

- G9/G10 の GPIO マトリクス経由の SWD で、G474 に書き込めるか。速さが足りないときは `adapter speed` を下げる。
- 5V_IN からの充電、電池の電圧の読み、液晶の表示位置と色。
