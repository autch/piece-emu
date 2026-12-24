# 省資源環境への移植とスリムダウン方策

**作成日**: 2026-11-22
**最終更新**: 2026-12-24（§10 にバースト実行ループ `Cpu::run()` を追加）
**状態**: 検討メモ・提案。§4.1（レベル 1）・§4.2・§4.3（ページ化のみ）・§4.4（二重確保の解消のみ）は実装済み（§9）。それ以外の速度・サイズの数値は特記なき限り机上の見積もりで、実測していない。
**対象ディレクトリ**: `src/core/`, `src/soc/`, `src/board/`, `src/system/`, `src/libretro/`

---

## 1. 目的と想定ターゲット

現在の `src/` はデスクトップ（および libretro 経由の Web / Android）を前提に、メモリを潤沢に使う作りになっている。本書は、マイコン級の小さな環境へ移植する際に

- 何が最低限必要か（下限）
- 現状どこにメモリと CPU 時間を使っているか
- どう削るか（`PIECE_MINIMAL` ビルドオプションを含む）

を整理する。具体的な想定ターゲットは ClockworkPi **PicoCalc**（Raspberry Pi Pico / Pico 2 を載せ替えて使う携帯端末）だが、方策の大半はターゲットに依存しない。また libretro 版（特に Emscripten / Android）にもそのまま効く。

---

## 2. P/ECE エミュレーションに必要な資源の下限

| 資源 | P/ECE 実機 | エミュレータ側で必要なもの |
|---|---|---|
| CPU | S1C33209 24 MHz（ターボ時 48 MHz） | 実機 24 MHz 相当で概算 10〜15 MIPS のゲスト命令実行（ウェイト込み、HALT 待ちを除く。**要実測**） |
| 内蔵 RAM | IRAM 8 KB | 8 KB（0 ウェイト、ランダムアクセス） |
| 外部 SRAM | 256 KB | **256 KB を高速ランダムアクセス可能な RAM に置く必要がある**。アプリ（.pex）は SRAM 上で実行されるため命令フェッチもここから来る |
| Flash | 512 KB〜2 MB（PFI） | 読み出しが主。カーネルは Flash 上で実行される。書き込みはまれ（PFFS 更新時） |
| LCD | 128×88, 4 階調 | VRAM 4 KB 程度 + ホスト表示への変換 |
| 音声 | PWM（HSDMA Ch1 駆動） | 数 KB のリングバッファ |

**ゲスト RAM 264 KB（SRAM + IRAM）が、どれだけ削っても残る下限**であり、これを低レイテンシの RAM に載せられるかどうかが移植可否をほぼ決める。

---

## 3. 現状のメモリ消費の内訳

ホスト 64bit ビルド基準。Pico 等 32bit 環境ではポインタ・`std::function` が半分程度になるが、桁は変わらない。

> 本節は本書作成時（2026-11-22）の内訳で、§4 の検討の出発点として残している。2026-11-26 の実装（§9）で、命令ディスパッチ表は 8 KB、IO ハンドラ表は約 50 KB、`PIECE_MINIMAL=1` の libretro コアでは shadow SRAM が 0 になった。各行の「→」の後が実装後の値。行番号は作成時点のもの。

| 項目 | 場所 | サイズ | 用途 | 必要性 |
|---|---|---|---|---|
| ゲスト SRAM `sram_` | `core/bus.hpp` | 256 KB | エミュレーション本体 | **必須** |
| ゲスト IRAM `iram_` | `core/bus.hpp` | 8 KB | エミュレーション本体 | **必須** |
| `shadow_sram_` | `core/bus.hpp:229` | **1 MB**（SRAM 1 バイトごとに `uint32_t` の最終書き込み PC）→ `PIECE_MINIMAL=1` では 0 | デバッグ（書き込み元追跡） | 不要（デバッグ専用） |
| Flash イメージ `mem_` | `FlatFlashRom` / `Sst39vf` | 512 KB〜2 MB（起動時は二重確保 → 1 枚のみ） | Flash 内容のコピー | 内容は必須、**RAM 上に持つ必要はない** |
| 命令ディスパッチ表 `Cpu::dispatch_` | `core/cpu.hpp:189` | 512 KB（32bit で 256 KB）= 65536 × 関数ポインタ → 8 KB（`insn >> 6` で引く 1024 エントリ） | 命令デコード | 形を変えれば数 KB で済む |
| IO ハンドラ表 `io_handlers_`（現 `io_pages_`） | `core/bus.hpp:225` | 約 12 MB（32bit で約 6 MB）= `IOHANDLER_SPAN/2`（128K エントリ）× `std::function` 3 個 → 約 50 KB（256 B 単位のページ表、使用ページのみ確保） | IO レジスタ振り分け | 実際に使うのは数百エントリ |
| LCD 画素バッファ | `LcdFrameBuf::pixels`、`S6B0741::to_pixels()` 出力、`take()` 受け側 | 11 KB × 複数（1 画素 1 バイト） | フロントエンドへの受け渡し | 縮小可 |
| `LcdRenderer::render_buf_` | `host/lcd_renderer.hpp` | ARGB × 拡大率 | SDL 描画 | SDL フロントエンド専用 |
| サウンドリング `ring_` | `soc/peripheral_sound.hpp:122` | 8 KB | 音声出力 | 必須だがサイズは調整可 |
| `std::function` コールバック群 | HSDMA / INTC / Sound / ClkCtl / WDT 等 | 小（数百 B） | ペリフェラル間配線 | RAM よりもヒープ確保・コードサイズが問題 |
| ウォッチポイント / ブレークポイント | `Bus::watchpoints_`、`Cpu::breakpoints`（`unordered_set`） | 空なら小 | デバッグ | 不要 |
| 診断文字列 | `diag_warn/fault`、`piece::strprintf`（`vsnprintf` ラッパー） | fault 時のみ一時的にヒープ | 診断 | 縮小可 |

IO 表について補足すると、実際にハンドラが登録されているのは `0x040140`〜`0x0402DF` 付近（INTC / CLKCTL / T8 / T16 / ポート / BCU / WDT / RTC / SIF3 / サウンド関連）と `0x048120`〜`0x04813F`（HSDMA）程度、加えて semihosting の `0x060000` 以降のみである。

---

## 4. スリムダウン方策

### 4.1 `PIECE_MINIMAL` ビルドオプション

デバッグ・診断系をまとめてコンパイル時に外すオプションを導入する。ホスト版（`piece-emu`, `piece-emu-system`, headless）の挙動は変えない。

現状、`core/` には `#ifdef` による切り替えが一切なく、**libretro 版にも shadow SRAM（1 MB）、ウォッチポイント/ブレークポイント検査、遅延スロット診断、逆アセンブラ、診断文字列整形がそのまま入っている**（`src/libretro/CMakeLists.txt` の `PIECE_LIBRETRO_SOURCES` はファイル単位で GDB / semihosting / ELF ローダを除外しているだけ）。

不具合報告の手がかりを残したい libretro 版と、極限まで削りたいマイコン版で要求が異なるため、2 段階にする。

| レベル | 想定 | 外すもの | 残すもの |
|---|---|---|---|
| `PIECE_MINIMAL=0`（既定） | ホスト版 | なし | 全機能 |
| `PIECE_MINIMAL=1` | libretro 版 | shadow SRAM、ウォッチポイント、ソフトウェアブレークポイント、遅延スロット違反の詳細診断 | fault の種別コードと PC を記録する軽量な診断（libretro では `retro_log` に出す） |
| `PIECE_MINIMAL=2` | マイコン版（Pico 2 等） | レベル 1 に加え、逆アセンブラ（`cpu_disasm.cpp`）、`piece::strprintf` / `std::string` による文字列整形、`StderrDiagSink`、レジスタダンプ整形 | fault コード + PC + 最小限のカウンタ（固定長リングに記録） |

CMake 側は `option` / キャッシュ変数で `PIECE_MINIMAL` を受け、`target_compile_definitions(... PIECE_MINIMAL=<n>)` で全ライブラリに伝播させる。libretro の `PIECE_LIBRETRO_ONLY=ON` ビルドでは既定を 1 にする。

#### 対象箇所

| 箇所 | 現状 | `PIECE_MINIMAL>=1` での扱い |
|---|---|---|
| `Bus` コンストラクタ（`core/bus.cpp:37`） | `shadow_sram_(sram_size, 0xFFFFFFFF)` を常に確保 | メンバごと除去。`shadow_last_writer()` は常に「未追跡」を返す |
| `Bus::read*/write*`（`core/bus.cpp:93,130,158,191,229,285,322`） | アクセスごとに `if (!watchpoints_.empty())` → `fire_wp` / `update_shadow` | 分岐ごと除去 |
| `Cpu::step`（`core/cpu_core.cpp:318`） | 毎命令 `breakpoints.empty()` を検査 | 除去 |
| 遅延スロット検査（`core/cpu_core.cpp:350-380`） | 遅延分岐ごとに `DC_HARD/SOFT` を判定し `diag_fault/warn` | 実機相当の実行のみ残し、判定と診断は除去（レベル 1 では fault コードのみ記録でも可） |
| 非整列アクセス（`core/bus.cpp:117,178,273,310`） | `DiagEvent` を組み立てて `diag_->report` | fault フラグとコード・アドレスの記録のみ |
| 未定義命令（`core/cpu_core.cpp:68-79`） | 逆アセンブラ + `piece::strprintf` で詳細文字列生成 | レベル 2 ではコードと PC のみ。逆アセンブラがリンクから外れる |

#### 効果の性質

- **RAM**: 効くのは shadow SRAM の 1 MB がほぼ全て。それ以外の診断系は定常状態ではほとんど RAM を使っていない。
- **ホットパスのコードサイズ**: `std::string` を組み立てるコードは fault 時にしか通らなくても、ハンドラ内にインライン展開されると関数を膨らませる。マイコンではホットパスを RAM に置く必要がある（§5.1）ため、ここは実質 RAM 消費になる。
- **速度**: メモリアクセスごと・命令ごとの分岐が消える。
- **Flash（コード）サイズ**: 逆アセンブラ、文字列整形、iostream / 例外まわりの libstdc++ 依存が減る。

効果はホスト上でも `-Os` ビルドで `nm --size-sort -S` を比較すれば事前に確認できる。

### 4.2 命令ディスパッチ表の縮小

`std::array<Handler, 65536>` は 16bit 命令語を直接引く表で、32bit 環境でも 256 KB ある。マイコンでは RAM に置けず、Flash（XIP）に置くとキャッシュを溢れさせて遅い。

方策:

- S1C33 の命令はクラス（上位 3 bit）と opcode フィールドでほぼ決まるため、**上位 6〜8 bit 程度で引く小さな表（64〜256 エントリ）+ ハンドラ内でのサブデコード**、または 2 段の表にする。表は数百 B〜数 KB に収まる。
- ハンドラが命令語からオペランドを取り出す処理は既にハンドラ側にあるので、表のキー幅を縮めても影響範囲はディスパッチ部分に限られる。
- 表を `const` にして初期化をコンパイル時に済ませる（現在は静的初期化時に `build_table` で構築している）。

### 4.3 IO ハンドラ表のまばら化

128K エントリ × `std::function` 3 個を、実使用範囲だけを持つ構造にする。

- 使用範囲は §3 のとおり数ブロックしかないので、**ページ（例: 256 B 単位）ごとのポインタ表 + 使用ページだけ実体を確保**する 2 段構成が素直。あるいはアドレス範囲で `switch` して各ペリフェラルの `read/write` を直接呼ぶ。
- `std::function` は **関数ポインタ + `void*` コンテキスト**に置き換える。キャプチャ付きラムダのヒープ確保を避けられ、エントリも 8〜12 B になる。
- これはホスト版でもキャッシュ効率が上がるので、`PIECE_MINIMAL` に関係なく常に適用してよい。

### 4.4 Flash イメージを RAM に持たない

現在は PFI 全体（512 KB〜2 MB）を `mem_` にコピーしている。

- マイコンでは PFI をホスト側の不揮発メモリ（RP2350 なら XIP Flash）に置き、**読み出しはそこを直接メモリマップして参照**する。`FlashDevice` は既に抽象化されている（`core/flash_device.hpp`）ので、「外部ポインタを参照する読み出し専用 + 書き込みオーバーレイ」実装を追加する形にできる。
- ゲストの Flash 書き込み（SST39VF の Word-Program / Sector-Erase）は、**書き込まれたセクタだけ 4 KB 単位で RAM にコピー**し、読み出しはオーバーレイを優先する。オーバーレイの枚数に上限を設け、溢れたら遅延書き戻しする。`Sst39vf` の dirty セクタ管理と `PfiWriteback` のデバウンスと同じ考え方で済む。
- ホスト Flash への書き戻しは XIP を一時停止する必要がある（RP2350 では書き込み中は Flash 上のコードを実行できず、もう一方のコアも止める必要がある）ため、エミュレーション中ではなく一時停止時・終了時にまとめて行う。
- （§9 で解消済み）`Bus` のコンストラクタが既定の `FlatFlashRom`（`flash_size` 分）を確保し、その後 `install_flash_device()` で差し替える当時の手順は、**起動時に Flash 2 枚分が同時に確保される**。コンストラクタに `FlashDevice` を直接渡すか、既定デバイスを空にして遅延確保する。

### 4.5 LCD・音声バッファ

- LCD は `S6B0741::vram_`（16 × 256 B = 4 KB）を正とし、フロントエンドは**そこから直接ホスト表示形式の行バッファに変換して転送**する。中間の 128×88（1 画素 1 バイト）バッファを経由しない。CPU スレッドと表示スレッド（コア）間の受け渡しが必要なら、2bpp（2.8 KB）のダブルバッファで足りる。
- サウンドリング（8 KB）はホスト出力（DMA + PWM 等）の周期に合わせて縮小可能。

### 4.6 ヒープ・例外・標準ライブラリ依存

- `std::function`、`std::vector` の実行時確保、`std::unordered_set`、`std::string` は、固定長配列・関数ポインタに置き換えるか、`PIECE_MINIMAL` で除外する。マイコン環境では起動時に一度だけ確保し、実行中はヒープを使わないのが望ましい（断片化と確保失敗の回避）。
- 文字列整形は `vsnprintf` ベースの `piece::strprintf` に統一済み（2026-11-26、`std::format` と自前フォールバックを廃止）。newlib-nano の printf でも動く。arm-none-eabi では `uint32_t` が `unsigned long` なので、`%X` / `%u` の箇所は `-Wformat` 警告に従って `PRIX32` 等に直す。
- 例外・RTTI を無効化してビルドできるようにする（`-fno-exceptions -fno-rtti`）。現状で例外を投げている箇所（ローダ等）はエラーコード返しにする。
- iostream を使わない（libstdc++ のロケール関連が大量に引き込まれる）。
- C++ 機能は libretro buildbot 制約（gcc-9 相当、`AGENTS.md` 参照）の範囲に収まっているので、組み込み向け GCC でも概ね問題ないはず。

---

## 5. 速度面の方策

### 5.1 ホットパスを RAM に置く

RP2350 などの XIP マイコンでは、コードは基本的に外部 Flash から実行され、XIP キャッシュは小さい（RP2350 で 16 KB）。インタプリタの命令ループ、命令ハンドラ、`Bus::read*/write*/fetch16`、タイマの `tick` は SRAM にコピーして実行する（pico-sdk の `__not_in_flash_func` 相当）。§4.1 の診断系除去でホットパスを小さくしておくことが、そのまま RAM 節約になる。

### 5.2 HALT 中の早送り

P/ECE のアプリは多くの時間を `halt` で割り込み待ちに費やす。HALT 中は命令を 1 つずつ回さず、**次のタイマ / DMA イベント時刻まで一気にサイクルを進める**。既存の `Timer16bit::tick()` は O(1) で任意サイクル進められる設計なので相性がよい。必要 MIPS は「実行区間」のみで決まるようになる。

### 5.3 マルチコア分担

`piece-emu-system` のスレッド分担（CPU スレッド / 表示スレッド）と同様に、デュアルコアのマイコンでは

- コア 0: CPU + SoC ペリフェラル（`CpuRunner` 相当）
- コア 1: LCD 転送、音声出力、入力ポーリング、ホスト Flash への書き戻し

と分ける。受け渡しは `LcdFrameBuf` と同じく「最新フレームが勝つ」方式でよい。

### 5.4 その他

- 命令フェッチ・データアクセスの高速パス（SRAM 範囲判定を先頭に置く現在の `Bus::fetch16/read16` の作り）はマイコンでも有効。
- 64bit サイクルカウンタは Cortex-M33 でも許容範囲だが、ホットループ内では 32bit の差分で数えて、イベント処理時に 64bit に足し込むほうが速い。
- 2 段の命令デコード（§4.2）にすると間接分岐が増える可能性があるので、実機でのベンチマークで判断する。

---

## 6. ターゲット別の評価

### 6.1 Raspberry Pi Pico 1（RP2040）: 実用困難

- SRAM は合計 264 KB で、**ゲスト RAM 264 KB だけで使い切る**。エミュレータ自身の状態・スタック・表示バッファが入らない。
- PicoCalc の基板上には 8 MB PSRAM があるが、**PIO による 1bit SPI 接続**である（§6.2 の表を参照。QSPI/XIP ではない）。1 回のランダムアクセスにコマンド・アドレス 32bit の送出が要り、µs オーダーかかる。SRAM 上で実行されるアプリの命令フェッチ毎に PSRAM を読むことになるので致命的に遅い。
- Cortex-M0+ でのインタプリタは 1 命令 30〜50 サイクル程度と見込まれ、オーバークロックしても 5〜8 MIPS 程度で、実機 24 MHz に届かない。

### 6.2 Raspberry Pi Pico 2（RP2350）/ PicoCalc: 条件付きで可能

#### PicoCalc のハードウェア構成

ClockworkPi 公式リポジトリのサンプルコード（`PicoCalc/Code/`。`picocalc_helloworld/` と `pico_multi_booter/` 以下）から読み取った値。Pico 1 / Pico 2 で共通。

| 機能 | 接続 | 根拠 |
|---|---|---|
| LCD | ILI9488、320×320、SPI1（SCK=GP10, MOSI=GP11, MISO=GP12, CS=GP13, DC=GP14, RST=GP15）。初期化で COLMOD=0x66（**18bit カラー、1 画素 3 バイト**）、MADCTL=0x48（MX, BGR）。SPI クロックはサンプルで 25 MHz（50 MHz の定義もコメントアウトで残っている） | `picocalc_helloworld/lcdspi/lcdspi.{h,c}`、PicoMite `SPI-LCD.h` も 25 MHz |
| PSRAM | 8 MB、**PIO による 1bit SPI**（CS=GP20, SCK=GP21, MOSI=GP2, MISO=GP3）。ドライバは `rp2040-psram`（APS6404L 等を想定、作者は RP2040 280 MHz・SPI 140 MHz での動作を報告） | `picocalc_helloworld/CMakeLists.txt`、`rp2040-psram/README.md` |
| キーボード | STM32 経由、I2C1（SDA=GP6, SCL=GP7）、アドレス 0x1F、10 kHz | `picocalc_helloworld/i2ckbd/i2ckbd.h` |
| 音声 | PWM、L=GP26 / R=GP27 | `picocalc_helloworld/pwm_sound/pwm_sound.h` |
| SD カード | SPI0（SCK=GP18, MOSI=GP19, MISO=GP16, CS=GP17）、カード検出 GP22 | `pico_multi_booter/sd_boot/config.h` |

PSRAM のデータ線は MOSI / MISO の 2 本しかなく、しかも連続した GPIO ではない。そのため QSPI 化はできず、RP2350 の QMI（XIP の 2 チップ目）にも載せられない。**Pico 2 でも PSRAM はメモリマップされない低速な外部記憶**として扱う必要がある。

#### 評価

- SRAM 520 KB。ゲスト RAM 264 KB を内部 SRAM に置いて約 250 KB 残る。§4 の方策を適用した後の見込み:

  | 用途 | 見込み |
  |---|---|
  | ゲスト SRAM + IRAM | 264 KB |
  | LCD まわり | 数 KB〜十数 KB |
  | サウンド | 4〜8 KB |
  | Flash 書き込みオーバーレイ | 数セクタ = 十数 KB |
  | 命令デコード表 / IO 表 | 数 KB |
  | RAM に置くホットパスのコード | 数十 KB（要計測） |
  | 合計 | 300 KB 強。残りをスタック、SD / FS バッファ、表示 DMA に回す |

- PFI は Pico 2 の 4 MB Flash に置き XIP で参照（§4.4）。カーネルは Flash 上で実行されるため、XIP キャッシュミスのコストは要計測。PFI の入れ替えは SD カードから読み込んで内蔵 Flash に書き込む形にする（エミュレーション開始前に行うので XIP 停止の問題はない）。
- PSRAM はゲストのメモリには使えないが、次の用途には向く。
  - Flash 書き込みオーバーレイ（§4.4）の退避先。ゲストの Flash 書き込みはまれなので、よく使うセクタだけ内部 SRAM に置き、残りを PSRAM に置けば、内部 SRAM の消費を固定の小さな枠に抑えられる。
  - 内蔵 Flash に書き戻すまでの PFI 変更分の保持、セーブステート、複数 PFI の切り替え用バッファ。
- Cortex-M33 で 1 命令 12〜20 サイクル程度と見込むと、250〜300 MHz のオーバークロックで 12〜25 MIPS。HALT 早送り（§5.2）と併せれば、**24 MHz 動作のタイトルは実速圏内に入る見込み**。**48 MHz ターボモードを使うタイトル（luaspd など clippce 系）は厳しい**。
- 周辺機器の対応:
  - LCD: 128×88 を整数 2 倍の 256×176 にして中央表示する。1 画素 3 バイトなので全画面で約 135 KB になり、転送時間は SPI クロックに比例する。

    | SPI クロック | 全画面転送 | 上限フレームレート |
    |---|---|---|
    | 25 MHz（サンプルの既定値） | 約 43 ms | 約 23 fps |
    | 50 MHz | 約 22 ms | 約 46 fps |
    | 75 MHz（RP2350 の clk_peri 150 MHz の 1/2） | 約 14 ms | 約 70 fps |

    25 MHz のままでは P/ECE の画面更新（多くのタイトルで 30〜60 fps 程度と見込まれる）に追いつかない。ILI9488 の書き込みサイクルのデータシート上の規格は 50 MHz より低いが、サンプルに 50 MHz の定義が残っており、実機でどこまで上げられるかは要確認。加えて次の工夫を併用する。
    - **行単位の差分転送**：直前に送った 2bpp フレームと行ごとに比較し、変化した行の範囲だけを `CASET/PASET` で指定して送る。静止部分の多い画面で効く。
    - 転送は DMA で行い、コア 1 側で処理する。CPU エミュを止めない。
    - 4 階調から RGB666 への変換は行バッファ単位の小さな表引きで済む（§4.5）。
  - 音声: GP26/GP27 の PWM でステレオ出力（P/ECE はモノラルなので同じ値を出す）。PWM の更新は DMA で行い、HSDMA Ch1 の IRQ 周期に合わせる（`project_sound_irq_anchoring` の知見を流用）。
  - 入力: STM32 が管理するキーボード（I2C 0x1F）から P/ECE のボタンに割り当てる。I2C は 10 kHz と低速なので、1 回の読み出しに ms 単位かかる。CPU エミュのコアではなくコア 1 側で定期的に読み、結果だけを共有変数で渡す（`shared_buttons` と同じ方式）。
  - PFI の置き場: SD カード（SPI0）から選んで内蔵 Flash に書き込む。
  - USB（P/ECE の PDIUSBD12）: 非対応。

### 6.3 その他の候補（未調査）

- 内部 SRAM が 512 KB 程度あり、キャッシュ経由で高速に PSRAM を参照できるマイコン（例: ESP32-S3 + Octal PSRAM）も候補になりうる。PSRAM がキャッシュ経由でメモリマップされる構成なら、ゲスト SRAM を PSRAM に置いても Pico 1 の PIO SPI よりはるかにましだが、キャッシュミス時のレイテンシの実測が必要。
- libretro 版（Emscripten / Android / 低スペック ARM SBC）は資源的な制約は小さいが、§4.1〜4.3 によるメモリ削減と高速化の恩恵は受ける。

---

## 7. 進め方

1. **必要 MIPS の計測**: `piece-emu-headless-system` で代表タイトル（24 MHz 系と 48 MHz 系の両方）を走らせ、エミュ 1 秒あたりのゲスト実行命令数と HALT 比率を記録するカウンタを追加する。
2. **ホスト側でのスリム化**（ホスト版の挙動は変えない）。**1〜4 は実装済み（§9）**:
   1. IO 表のまばら化と関数ポインタ化（§4.3）。常時適用。
   2. `PIECE_MINIMAL` の導入（§4.1）。まず shadow SRAM / ウォッチポイント / ブレークポイントから。libretro 版の既定を 1 にする。
   3. `Bus` コンストラクタの Flash 二重確保の解消（§4.4）。
   4. 命令ディスパッチ表の縮小（§4.2）。ホスト上でベンチマークして劣化がないことを確認。
   5. 外部ポインタ参照 + 書き込みオーバーレイ型の `FlashDevice`（§4.4）。
3. **組み込みビルドの準備**: `-fno-exceptions -fno-rtti`、iostream 非依存で `piece_core` / `piece_soc` / `piece_board` がビルドできることを確認する。
4. **実機ベンチマーク**: `piece_core` だけを Cortex-M33 向けにクロスビルドし、Pico 2 上で命令ループのベンチマークを取って 1 命令あたりのホストサイクルを実測する。1 の結果と突き合わせて、実速で動くタイトルの範囲を判断する。
5. **PicoCalc フロントエンドの作成**: libretro フロントエンドと同列の新フロントエンドとして、LCD 転送・音声・キーボード・PFI オーバーレイ書き戻しを実装する。

回帰確認には、各段階で `ninja -C build-src test`、bare-metal 生成テスト（`src/tests/bare_metal/gen`）、headless-system の VRAM ハッシュ比較（`docs/headless-system-script.md`）を使う。

---

## 8. 未検証事項

- ゲスト側の必要 MIPS（§7-1 で計測予定）
- Cortex-M33 上での 1 命令あたりホストサイクル数
- RAM に置くべきホットパスのコードサイズ
- RP2350 の XIP キャッシュミスがカーネル実行速度に与える影響
- PicoCalc の ILI9488 を SPI 何 MHz まで安定して駆動できるか
- P/ECE タイトルの実際の画面更新頻度と、行単位差分転送の効果
- PSRAM（PIO SPI）のランダムアクセスのレイテンシ実測値（Flash オーバーレイの退避先として使う場合）

（PSRAM の接続方式と LCD コントローラの型番は、2026-11-24 に ClockworkPi 公式リポジトリのサンプルコードで確認済み。§6.2 の表を参照）

---

## 9. 実装状況（2026-11-26）

§7-2 の 1〜4 を実装した。ホスト版の挙動は変えておらず、すべての段階で出力が一致することを確認している。

| 項目 | 実装 | 常時 / 条件付き |
|---|---|---|
| 命令ディスパッチ表（§4.2） | 2 段表ではなく、**キーを `insn >> 6` にした 1024 エントリの 1 段表**にした。デコードが見るのは bit[15:6]（クラス・op1・op2）だけで、bit[5:0] は常にハンドラ側で取り出すオペランドなので、表引きの回数は 1 回のまま。512 KB → 8 KB（64bit）。`core/cpu.hpp` の `DISPATCH_SHIFT` | 常時 |
| IO ハンドラ表（§4.3） | 256 B（128 スロット）単位の**ページ表**にし、ハンドラが登録されたページだけ確保する（`Bus::io_pages_` / `io_slot()`）。約 12 MB → 約 50 KB。`std::function` から関数ポインタ + コンテキストへの置き換えは、登録箇所が約 100 か所あり差分が大きいため見送った（ヒープ確保は登録時の 1 回だけ） | 常時 |
| Flash 二重確保（§4.4） | `Bus(sram_size, std::unique_ptr<FlashDevice>)` コンストラクタを追加し、全フロントエンド（`piece-emu` / `-system` / `-headless-system` / libretro）を移行。`install_flash_device()` は残してある | 常時 |
| `PIECE_MINIMAL`（§4.1） | **レベル 1 のみ**。`core/build_config.hpp` で定義し、libretro コアだけに `PIECE_LIBRETRO_MINIMAL`（CMake キャッシュ変数、既定 1）で適用する。shadow SRAM・ウォッチポイント・ソフトウェアブレークポイントを除去（Bus の API は no-op として残し、`has_watchpoints()` は定数 false） | libretro のみ |

レベル 1 でも、遅延スロット違反・EXT 不適合の検査と診断は**残した**。HARD 違反は CPU を停止させるため、除去するとエミュレーションの挙動自体がレベル 0 と食い違うからである。レベル 2（逆アセンブラ・文字列整形の除去）は未実装。

### 計測結果（x86-64 Linux, gcc, Release + LTO）

`dhrystone_ns.pfi` を `piece-emu-headless-system` で 1200 フレーム実行（約 5.5 億サイクル）、3 回の値:

| ビルド | 実行時間 |
|---|---|
| 変更前 | 2.73〜2.80 s |
| 変更後（レベル 0） | 2.30〜2.37 s（約 16% 短縮） |

libretro コアを dlopen する最小ドライバで 6000 フレーム実行:

| ビルド | ピーク RSS | Dhrystone 実行時間 | `.so` サイズ |
|---|---|---|---|
| 変更前 | 約 20.3 MB | 1.26〜1.28 s | 356 KB |
| 変更後・`PIECE_LIBRETRO_MINIMAL=0` | 約 7.0 MB | 1.22〜1.25 s | 352 KB |
| 変更後・`PIECE_LIBRETRO_MINIMAL=1`（既定） | 約 5.9 MB | 1.15〜1.21 s | 348 KB |

### 実機計測（Anbernic RG353M / dArkOS, 2026-11-27）

変更前後の libretro コアを RetroArch で動かし、`top` で RetroArch プロセスの CPU 使用率とメモリ使用率を読んだ。RG353M は RK3566（Cortex-A55 ×4, 最大 1.8 GHz, インオーダ実行）、RAM 2 GB。

| タイトル | 内容 | CPU 変更前 | CPU 変更後 | メモリ 変更前 → 後 |
|---|---|---|---|---|
| sbrg | リアルタイムワイヤフレーム 3D、ADPCM のループ再生 | 64〜65% | 59〜61% | 6.3% → 5.5% |
| spout | 物理演算パーティクル、サウンドなし | 41〜45% | 39〜43% | 6.3% → 5.5% |
| bwings | スプライト / BG、muslib によるリアルタイム波形合成 | 57〜59% | 54〜57% | 6.3% → 5.5% |

CPU 使用率は `top` のプロセス合計で、RetroArch のビデオ・音声スレッドを含み複数コアに分散している。**コアあたりでは 20% 程度**である。

考察:

- **メモリ**: 0.8 ポイント（2 GB の 0.8% ≈ 15 MB）の減少は、ホストでのピーク RSS 削減（約 20 MB → 約 6 MB、約 14 MB 減）とほぼ一致する。残りの 5.5% の大半は RetroArch 本体で、コアの寄与は 6 MB 程度。
- **CPU**: 3 タイトルとも 2〜4.5 ポイント（相対 4〜7%）下がった。プロセス全体の値なので、変わらない RetroArch 側の処理で薄まっており、ホスト計測（dhrystone −16%）より小さく出ている。Cortex-A55 の L1D は 32 KB で、旧 512 KB のディスパッチ表はキャッシュを大きく汚していたため、表の縮小が主な効き所と考えられる。
- **タイトル間の差はゲスト側の負荷**: libretro コアはサウンドの有無にかかわらず毎フレーム 32 kHz 分の音声（無音で埋める）を渡すので、RetroArch 側の音声処理はどのタイトルでも同じである。spout と他 2 本の差（15〜20 ポイント）は、ゲストが ADPCM デコードや muslib の波形合成、ワイヤフレーム描画で HALT せずに命令を実行し続ける時間の差と見られる。改善幅がタイトルによらずほぼ一定なのは、効果が「1 命令あたりのコスト」の削減であることと整合する。
- **方策への含意**: 負荷を決めるのは実行命令数なので、1 命令あたりのコストを下げる方策（ディスパッチ、バス fast path）は全タイトルに効く。HALT 早送り（§5.2）は spout のような HALT の多いタイトルにしか効かない。§7-1 の「必要 MIPS の計測」（ゲスト実行命令数と HALT 比率のカウンタ）で、この見立てを数値で確かめられる。
- **他ターゲットの目安**: インオーダの Cortex-A55 1.8 GHz でコアあたり 20% 程度なので、同等クラスの CPU（Switch の Cortex-A57 1.02 GHz など）なら余裕がある。数倍遅い CPU でも 24 MHz 動作のタイトルなら届く可能性があるが、未計測。

### 同一性の確認

- headless-system の VRAM ハッシュ列（`images/piece.pfi`、`images/old/piece.pfi`、`dhrystone_ns.pfi`）が変更前とバイト単位で一致。
- libretro ドライバで、全ビデオフレームと音声サンプルの FNV-1a ハッシュが変更前・レベル 0・レベル 1 の 3 ビルドで一致。
- ユニットテスト（200 件）、bare-metal 手書きテスト（10 件）、生成テスト（12 バイナリ / 1,659 ケース）はすべて通過。
- libretro コアは `piece-xenial-gcc9`（gcc 9.4）コンテナでもビルドできる。

---

## 10. バースト実行ループ `Cpu::run()`（2026-12-24、既定オフ）

§9 の結果から、負荷を決めるのは 1 命令あたりのコストである。そこで、関数ポインタのディスパッチ表とハンドラはそのままに、命令ごとの `Cpu::step()` 呼び出しを `Cpu::run(total, stop)` に置き換えられるようにした。**実験的なオプションで、既定はオフ**（従来の `step()` ループ）である。libretro コアではビルドオプション、`piece-emu-system` と `piece-emu-headless-system` では起動時の `--burst-run` で有効にする（トレース・ブレークポイント・ウォッチポイント・`--max-cycles` の使用中と GDB 接続中は `step()` で動く）。

```sh
cmake -S src -B build-burst -DPIECE_LIBRETRO_ONLY=ON -DCMAKE_BUILD_TYPE=Release \
      -DPIECE_LIBRETRO_BURST_RUN=ON
```

- **命令ごとの検査**: EXT 直後・遅延スロットの可否を `insn >> 6` で引く 1 KB の表で判定する。違反の疑いがあれば `step()` に戻すので、その診断と fault は従来と同じコードが出す。
- **フェッチ窓**: `Bus::fetch_window()` が、実行中の領域のホストポインタ・範囲・サイクル単価を保持する。ウェイト（`set_sram_wait()` / `set_flash_wait()`）、クロック比（`set_bus_clock_div()`）、Flash デバイスの変更で無効化する。無効化漏れはサイクル数のずれになるため、これらのメンバは private にして setter 経由に限定した。

libretro コアの CPU 時間（x86-64、gcc、Release + LTO、5 回の中央値）:

| タイトル | 変更前 | オフ | オン |
|---|---|---|---|
| dhrystone_ns（900 フレーム） | 0.691 s | 0.693 s | 0.377 s（−45%） |
| bwings_33（900） | 0.739 s | 0.728 s | 0.479 s（−35%） |
| odemaru_ll（900） | 0.807 s | 0.805 s | 0.525 s（−35%） |
| luaspd_ns（250） | 0.487 s | 0.481 s | 0.304 s（−37%） |
| piece（1500） | 0.312 s | 0.315 s | 0.218 s（−30%） |

10 タイトル × 1500 フレームの全映像・音声ハッシュは、変更前・オフ・オン・gcc 9.4 でのオンの 4 ビルドで一致した。`step()` との等価性は `src/tests/unit/test_cpu_run.cpp` が乱数命令列で確認する。

**未確認**: RG353M など ARM 実機、RetroArch 上での動作、Web（WASM）版。既定をオンにするのはこれらを確認してからとする。`piece-emu` は常に `step()` で動く。
