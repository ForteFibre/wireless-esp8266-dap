# M5Stack StickS3 で使う

wireless-esp8266-dap を M5Stack StickS3 で動かすための変更と、使い方。

## 配線

| 信号 | StickS3 | 基板の 5 ピン |
|---|---|---|
| SWCLK | Hat2 6 番（G6） | CLK |
| SWDIO | Hat2 8 番（G7） | DIO |
| UART TX（StickS3 → 基板） | Hat2 7 番（G1） | RX |
| UART RX（基板 → StickS3） | Hat2 9 番（G8） | TX |
| GND | Hat2 1 番（GND） | GND |
| 5 V（充電） | Hat2 15 番（5V_IN） | 基板側の 5 V（あれば） |

- Grove の赤（5V）と Hat2 の 3 番（EXT_5V）には何もつながない。M5PM1 の 5 V 昇圧を有効にすると出力になるからである。このファームは昇圧を有効にしない。
- 信号の 4 本（G1、G6、G7、G8）は Hat2 の 3〜5 列目に集めた。2 列を取り違えても電源のピンには当たらない。左右を逆に挿すと GND の線が 5V_IN に当たるので、挿す前に、Grove の GND と導通する端の穴を 1 番として確かめる。
- NRST の線は無い。書き込み後のリセットは SYSRESETREQ（ソフトリセット）で行う。
- UART は 115200 bps、8N1。

## 変更点（元のファームとの差）

- SWD を G6/G7 に移した。S3 の元の設定は FSPI の IO_MUX 直結で G11/G12 に固定されていたが、StickS3 ではこの 2 本がボタンで、外に出ていない。`components/DAP/source/spi_switch.c` で GPIO マトリクス経由に変えた。
- JTAG 用のピン（TDO、TDI、nTRST、nRESET）を、使っていない G5、G9、G10、G2 に逃がした。元の G9、G10、G13、G14 のうち、G13 は電源 IC の側、G14 は音声コーデックと重なる。G4 は Wi-Fi の LED の出力なので使わない。
- SWDIO を、チップが応答する間は入力に切り替えるようにした（`components/DAP/config/DAP_config.h`）。元のコードは S3 の GPIO モードだけこの切り替えが空で、応答を読めない。
- SWD の速度を、2 MHz 以上でも指定に従わせた（`components/DAP/source/DAP.c`）。元のコードは 2 MHz 以上で待ち時間を入れず、指定によらず約 20 MHz で動くので、G474 が応答しない。
- UART を G1/G8、115200 bps にし、UART の TCP 中継（ポート 1234）を有効にした。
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

- ポートが消えて書き込めないときは、側面の電源ボタンを約 2 秒押し、緑の LED が点滅したら離す。書き込みモードに入る（USB の ID は 303a:1001）。
- 書き込みモードから書いた後に起動しない（ログが `waiting for download` で止まる）ときは、`build-s3` の中で、esptool に `--after watchdog-reset` を付けて書く。

```sh
esptool --chip esp32s3 --port /dev/ttyACM0 -b 460800 --after watchdog-reset write-flash @flash_args
```

## OpenOCD から使う

OpenOCD-elaphureLink（https://github.com/windowsair/openocd-elaphurelink/releases）を使う。USBIP は要らない。

```sh
./bin/openocd \
  -f ./share/openocd/scripts/interface/elaphurelink.cfg \
  -c "cmsis-dap elaphurelink addr dap.local" \
  -c "transport select swd" \
  -f target/stm32g4x.cfg \
  -c "reset_config none" -c "adapter speed 5000" \
  -c "program build/firmware.elf verify reset exit"
```

`dap.local` が引けない環境では、画面の IP を書く。

`adapter speed` は `target/stm32g4x.cfg` より後に書く。このファイルが 2000 に設定するので、前に書くと上書きされる。10000 まで、読み出しで確かめた。応答しない（`No ACK`）ときや線が長いときは、1000 くらいまで下げる。

## PlatformIO から使う

`platformio.ini` の env に足す。`openocd_el` は OpenOCD-elaphureLink を展開した場所。

```ini
upload_protocol = custom
upload_flags =
  -f
  interface/elaphurelink.cfg
  -c
  cmsis-dap elaphurelink addr dap.local
  -c
  transport select swd
  -f
  target/stm32g4x.cfg
  -c
  reset_config none
  -c
  adapter speed 5000
upload_command = ${sysenv.HOME}/openocd_el/bin/openocd $UPLOAD_FLAGS -c "program {$SOURCE} verify reset exit 0x08000000"
monitor_port = socket://dap.local:1234
```

`upload_command` は 1 行で書く。PlatformIO は、複数行の値の 1 行目しか実行しない。`$SOURCE` は `.bin` なので、`program` に書き込み先のアドレスが要る。

`pio device monitor` で基板の UART を読める。

## 実機で確かめていないこと

- PlatformIO の Upload からの書き込み（同じ OpenOCD をコマンドで動かした書き込みは、G474 に約 376 KB を 5 MHz で、消去と照合を含めて約 14 秒だった）。
- UART。
- 5V_IN からの充電、電池の電圧の読み、液晶の表示位置と色。
