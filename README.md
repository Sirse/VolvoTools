# VolvoTools

Набор утилит для диагностики и прошивки ЭБУ **Volvo P3** (UDS / ISO 15765-2) через
J2534-адаптеры. Форк оригинального [prometey1982/VolvoTools](https://github.com/prometey1982/VolvoTools),
сокращённый до платформы P3: всё, что связано с D2/KWP/TP20/ME7 и платформами P1/P2,
не поддерживается.

| Утилита | Назначение |
|---|---|
| **VolvoFlasher** | прошивка и чтение флеш-памяти, подбор SecurityAccess PIN, низкоуровневые UDS-команды |
| **VolvoDiag** | диагностика UDS/OBD-II, сырой CAN, сценарии, реконструкция |
| **VolvoLogger** | потоковое логирование параметров по динамическим DID |

Утилиты работают с любыми J2534 DLL (PASS-THRU API) — тестировалось на DiCE,
Mongoose JLR и Tactrix Openport.

## Сборка

Требуется: git, Conan 2.x, CMake 3.16+, Python 3 (генерация встроенной конфигурации),
Visual Studio 2022 (toolset v143).

```
git clone https://github.com/Sirse/VolvoTools.git
cd VolvoTools
git submodule update --init
conan profile detect          # один раз
conan install . --build=missing
cmake --preset conan-default
cmake --build build --config Release
```

Готовые бинарники лежат в `build/<проект>/Release/`. Тесты собираются туда же
(`build/tests/Release/VolvoToolsTests.exe`) и прогоняются CI на каждой сборке;
локально их можно запустить через `ctest --test-dir build -C Release`.

---

## Общие соглашения

Общие ключи подключения у всех утилит:

| Ключ | Значение |
|---|---|
| `-d, --device` | имя (подстрока) J2534-адаптера; без него адаптер выбирается автоматически, если он один |
| `-f, --platform` | платформа: `p3`, `p3_y413`, `p3_y283_iam`, `p3_y283_icm`, `p3_p313_iam`, `p3_p313_icm`, `p3_y555_iam`, `p3_y555_icm`, `p3_y312h_iam`, `p3_y312h_icm` |
| `-e, --ecu` | ECU id, hex-байт (по умолчанию `0x10` — ECM) |
| `-b, --baudrate` | переопределение скорости шины; **без ключа** каждая шина открывается на своей конфигурационной скорости |
| `--debug` | подробный лог (пишется в `<утилита>.log`) |

Важно: разрядность бинарника должна совпадать с разрядностью драйвера адаптера
(x64-сборка не увидит 32-битный DLL Mongoose JLR, а x86-сборка не увидит
64-битный Tactrix Openport).

---

## VolvoFlasher

### `flash` — прошивка образа VBF

```
VolvoFlasher flash -f p3 -e 0x10 -i firmware.vbf -s sbl.vbf --program-mode bench
```

* `-i` — образ прошивки (VBF), `-s` — SBL (RAM-загрузчик) в VBF.
* `--program-mode vehicle|bench` — `vehicle` предварительно переводит автомобиль
  в функциональный programming mode через CEM; `bench` (по умолчанию) рассылает
  programming-session прелюдию.
* `--attach-running-sbl` — прошить через уже загруженный RAM-SBL (без загрузки/старта
  и повторного SecurityAccess: канонический SBL не реализует `0x27`). Подключённый
  резидент считается принадлежащим вызывающей стороне: Flasher не сбрасывает его ни
  после успеха, ни после ошибки, чтобы сохранить возможность повторной операции.
* `--skip-fall-asleep` — пропустить broadcast-прелюдию (модуль уже поднят).
* Для целей с `gatewaySubnode` (сейчас FLR `E0`) флешер автоматически переводит FSM
  в programming session и открывает GatewayStateAccess запросом `31 01 03 00 00 E0`
  перед SecurityAccess целевого APP/PBL. После запуска RAM-SBL `0x27` не повторяется.
* Перед SecurityAccess флешер выводит доступную идентификацию ECU (serial, HW,
  boot/software IDs, VIN и supplier/system data). В вывод попадают только ответившие
  DID; неподдерживаемые молча пропускаются и не прерывают прошивку.

**Прерывание.** До начала стирания Ctrl+C корректно останавливает процесс с полным
teardown. После первой erase-операции прошивка **неотменяема** и доводится до конца:
остановка посреди записи оставляет блок без валидного приложения. Повторный запуск
`flash` восстанавливает блок — питание не отключать.

### `read` — чтение памяти

```
VolvoFlasher read -f p3 -e 0x10 -s 0x1C0000 -sz 0x10000 -o dump.hex --format hex --sbl read_sbl.vbf
```

* `-s`/`-sz` — адрес и размер в hex; `--format hex|bin`; `-o` — файл результата.
* Дамп сохраняется даже при неполном вердикте целостности; статус CRC печатается
  и пишется в лог.

### `pin` — подбор SecurityAccess PIN (CEM)

```
VolvoFlasher pin                 # CEM-режим по умолчанию
VolvoFlasher pin -p AABBCCDDEE   # ручной режим: старт с заданного значения
```

По умолчанию сканируется окно `0xFFFF000000…0xFFFFFFFFFF` (старшие байты
зафиксированы на `FFFF`, 2^24 кандидатов) сверху вниз до нижней границы.
Найденное значение вида `FFFFxxxxxx` — это **hex-коллизия**, открывающая
SecurityAccess данного блока, а не заводской PIN из дампа CEM.
`-d` (вниз), `--floor`/`--ceil` (явное окно) и `-p` (стартовое значение) —
экспертный ручной режим.

### Прочие команды

| Команда | Действие |
|---|---|
| `wakeup` | функциональный сброс сети: `11 11`, затем `11 81` на `0x7DF` — сбрасывает все услышавшие модули, а не «будит» их |
| `diag` | проверка связи без записи: extended session + чтение серийника и ID ПО |
| `reset` | адресный ECUReset (`11 01`); `--functional` — аварийный broadcast `11 81` на `0x7DF` |
| `program` | вход в функциональный programming mode P3; `--hold N` держит TesterPresent N секунд после входа |
| `uds-raw` | сырые UDS-запросы и печать ответов, см. ниже |

### `uds-raw` — сырые запросы

```
VolvoFlasher uds-raw -f p3 -e 0x10 --wake --session ext --data "22 F1 90"
```

* `--data "hex"` — повторяемый ключ, каждый аргумент = отдельный запрос/ответ.
* `--sbl file.vbf` — загрузить и стартовать RAM-SBL и держать сессию для запросов
  к нему; `--program-mode` действует как во `flash`.
* `--wake` — burst `10 82` на `0x7DF` перед запросами; `--session` — вход в сессию
  (`none|default|programming|ext|extended` или hex-байт `01..7F`); `--no-wakeup` —
  не слать финальный ECUReset после SBL-сессии.

---

## VolvoDiag

Диагностическая утилита: UDS/OBD-II, сырой CAN, сценарии. Общие ключи те же
(`-d/-f/-e/-b/--debug`). Ошибки аргументов завершают процесс с кодом **2**,
отказ адаптера — **3**, таймаут шины — **4**, негативный ответ ECU — **5**,
провал проверки ответа — **6** (см. таблицу ниже).

### Риск команд и `--yes`

Команды, меняющие устойчивое состояние блока (запись DID, сброс, очистка DTC,
RoutineControl start/stop/scan, а также шаги сценариев с сервисами 11/14/2E/31/34/36),
требуют подтверждения `--yes`. Остальные — чтение и смену сессии — выполняются сразу.

### Устройства и конфигурация

| Команда | Действие |
|---|---|
| `list-devices` | список доступных J2534-адаптеров |
| `buses -f p3` | настроенные шины и ECU платформы |

### Идентификация и сессии

| Команда | Действие |
|---|---|
| `ident` | базовая идентификация ECU |
| `send --data "22 F1 90"` | произвольный UDS-запрос; `--format payload|frame`, `--session`, `--timeout-ms` |
| `session --type extended` | DiagnosticSessionControl (10) |
| `tester-present [--interval-ms N]` | TesterPresent (3E); с интервалом держит сессию живой, пока работает процесс |
| `ecu-scan` | опрос сконфигурированных ECU платформы |
| `reset [--type hard] --yes` | ECUReset (11); без `--yes` отклоняется; `--functional` — аварийный broadcast |

### DataByIdentifier

```
VolvoDiag did read -f p3 -e 0x10 --id F18C --id F1AF
VolvoDiag did write -f p3 -e 0x10 --id F1A0 --data "01 02" --yes
VolvoDiag did scan -f p3 -e 0x10 --from D100 --to D1FF -o did_scan.csv
```

### Диагностические коды (DTC)

| Команда | Действие |
|---|---|
| `dtc read [--status-mask FF] [--confirmed] [-o out.csv]` | reportDTCByStatusMask (19 02) |
| `dtc clear --yes` | очистка (14 FF FF FF) |
| `dtc snapshot --record ...` | снимки/freeze frame (19 04) |
| `dtc extended ...` | расширенные записи (19 06) |

### RoutineControl

```
VolvoDiag routine start -f p3 -e 0x10 --id 0301 --data "00001400" --yes
VolvoDiag routine results -f p3 -e 0x10 --id 0301
VolvoDiag routine-scan -f p3 -e 0x10 --from 0300 --to 03FF
```

### OBD-II

`obd vin`, `obd pid --pid ...`, `obd dtc-read`, `obd dtc-clear --yes` —
стандартные mode 01/03/04/09 поверх CAN.

### Сырой CAN

| Команда | Действие |
|---|---|
| `can send --can-id ... --data ...` | отправка одного кадра |
| `can request` | кадр + чтение ответов: `--count`, `--response-timeout-ms` (суммарный), фильтры `--filter-id/--filter-range/--filter-mask` |
| `can periodic` | периодическая отправка |
| `can replay -o replay.csv` | воспроизведение кадров из CSV монитора |
| `probe --from 700 --to 7FF --reassemble` | перебор ID запросов single-frame + сбор много-кадровых ответов (`incomplete` = усечено) |
| `monitor` | монитор шины в CSV; `--count`, `--duration-ms`, baseline-сравнение (`--baseline-compare/--baseline-record`) |
| `wake` | функциональный diagnostic-broadcast burst c hold-фазой; `--teardown` (сброс сети, требует `--yes`) |
| `gateway-state` | GatewayStateAccess (31 xx 03 00) — маршрутизация шлюза на субнодовый ECU; требует `--yes`, печатает сырой ответ |

### `gateway-state` — маршрутизация шлюза

Субнодовые ECU (например, FLR `E0` за FSM на общем CAN id `764`) отвечают на
Unlock/ActivateSBL только после перевода шлюза:

```
VolvoDiag gateway-state -f p3 --gateway 764 --target E0 --yes              # старт
VolvoDiag gateway-state -f p3 --gateway 764 --stop  --yes                  # стоп
VolvoDiag gateway-state -f p3 --gateway 764 --results --yes                # статус
```

Для Start команда сначала входит в programming session (`10 02`), затем кодирует адрес
цели как big-endian `uint16`: FLR `E0` превращается в option-record `00 E0`. Команда
печатает сырой ответ и `routineStatusRecord`. Во флешере тот же шаг включается только
для ECU с флагом `gatewaySubnode` в конфигурации.

### recon-capture

Захват параметризованных сырых кадров во время работы RAM-stub:

```
VolvoDiag recon-capture -f p3 --bus "CAN HS" \
  --req-id 7E0 --rsp-id 7E8 \
  --load-stub-bin stub.bin --stub-sha256 <sha256> --load-address 0x1400 \
  --capture-can-id 3C8 --capture-marker "AA BB" \
  --trigger-routine 0301:00001400 \
  --health-session "10 03" --health-session-expect "50 03" \
  --health-did "22 D1 00" --health-did-expect "62 D1 00" \
  -o capture.csv --manifest manifest.json
```

Манифест пишется даже при аварийном завершении; SHA-256 обязателен для загружаемого
стаба; health-гейт выполняется до сравнения reference-байтов.

### Сценарии (`script`)

TOML-сценарий исполняется в **одной персистентной UDS-сессии**: `prelude`
(wake/session/security) выполняется единожды, затем все шаги идут по тому же каналу с
keep-alive TesterPresent. Это штатная замена самописным циклам, где каждый вызов заново
проходил wake → session → security.

```toml
version = 1
name = "example"
# prelude выполняется один раз на всю сессию:
prelude = { wake = true, session = "extended", security = { pin_env = "VOLVO_PIN" }, tester_present = { interval_ms = 2000 } }
steps = [
    { name = "serial", uds = "22 F1 8C" },
    { name = "dids",   did_read = ["D100", "F18C", "F1A0"] },  # несколько DID одним шагом → did.csv
    { name = "reset",  uds = "11 01", expect = { positive = true } },
    { name = "pause",  delay_ms = 200 },
    # плотный опрос: 40 выборок с шагом 25 мс, таймаут/NRC не прерывают сценарий
    { name = "watch",  poll = "22 DF 01", count = 40, interval_ms = 25, expect = { positive = true } },
]
```

Типы шагов: `uds` (сырые байты + опциональный `expect`), `did_read` (массив DID),
`session`, `tester_present` (bool — подавлять ли ответ), `delay_ms`, `poll`. Ровно одна
операция на шаг.

**`poll` — плотный опрос-оракул.** Повторяет один запрос `count` раз с шагом
`interval_ms` (по умолчанию 0 — вплотную). В отличие от `uds`, ни таймаут, ни NRC, ни
непрошедший `expect` не прерывают сценарий: каждая попытка классифицируется и попадает
отдельной строкой в `poll.csv` со своими метками `t_start_us`/`t_end_us` (микросекунды от
старта сценария). Прерывает шаг только реальная ошибка передачи/устройства. Так вердикт
о том, что операция действительно выполнилась, читается из выборок, а не выводится из
«исключение не бросили».

* `expect` внутри `poll` работает как классификатор попытки, а не как жёсткая проверка:
  `outcome` принимает значения `ok` / `nrc` / `timeout` / `mismatch`.
* Итог шага сводится в `steps.csv` строкой вида `40 attempts: 31 ok, 4 nrc, 5 timeout, 0 mismatch`.
* Во время `poll` keep-alive TesterPresent не вставляется: трафик самого опроса и есть
  keep-alive, а вклинившийся `3E` исказил бы тайминги, ради которых шаг и нужен.
* Интервал отсчитывается от начала шага, а не от предыдущей попытки, поэтому одна
  медленная выборка не сдвигает всю серию с сетки опроса.

**Проверки ответа (`expect`, для `uds`- и `poll`-шагов):**

* `positive = true` — ответ должен быть положительным (не `7F`).
* `prefix = "50 03"` — ответ начинается с этих байт.
* `nrc = "31"` — ожидается именно этот отрицательный код (`7F <sid> 31`).
* `timeout = true` — ожидается отсутствие ответа. Нельзя сочетать с `nrc`/`positive`/`prefix`.

Провал `expect` останавливает сценарий с ненулевым кодом выхода по классу ошибки — кроме
`poll`-шагов, где он только помечает попытку как `mismatch`.

* `--file scenario.toml`; переменные — `--var NAME=VALUE` (повторяемо),
  подставляются в строковые значения `${NAME}`; неразрешённый маркер — ошибка загрузки.
  Свип (перебор PIN/адресов) делается внешним циклом по `--var` — нативных циклов в
  сценарии пока нет.
* Шаги с сервисами 11/14/2E/31/34/36 требуют `--yes` (проверяется до открытия устройства);
  для `poll` — так же, повтор запроса не делает его менее разрушительным.
* Артефакты в `--output-dir`: `summary.toml`, `scenario.resolved.toml`,
  `steps.csv`, `did.csv`, `poll.csv`, опциональный `--trace`.

Сырой кадровый лог с аппаратными метками даёт `monitor`: его CSV —
`time_ms,can_id,dlc,data,hw_time_us`, где `hw_time_us` — собственный микросекундный
таймстамп J2534-адаптера, снятый при прохождении кадра через интерфейс, без джиттера
планировщика хоста. Тайминговые выводы делаются по нему, а не по `time_ms`. `can-replay`
читает только первые четыре колонки и лишние игнорирует, так что лог монитора остаётся
пригодным для воспроизведения.
* `--dry-run` печатает шаги без открытия устройства (валидация схемы без шины).

---

## VolvoLogger

Потоковое логирование параметров блока через динамические DID (2C 02/03 + опрос 22):

```
VolvoLogger -f p3 -e 0x10 -v params.csv -o log.csv --interval-ms 100 -p 8
```

| Ключ | Значение |
|---|---|
| `-v` | CSV с описанием параметров (обязательный) |
| `-o` | файл вывода CSV (обязательный) |
| `-p` | сколько первых колонок печатать в консоль |
| `--interval-ms` | период опроса (по умолчанию 50) |
| `--uds-did-base` | база динамических DID (по умолчанию `F200`) |
| `--uds-did-max-data-size` | максимум байт на один DID (по умолчанию 7) |

Формат CSV параметров — строка заголовка:

```
Name,Address,Size,DataType,Bitmask,Unit,Signed,I,Factor,Offset,Comment
RPM,0x1234,2,,rpm,0,0.25,0,Обороты
```

`Address` и `Size` задают память значения; `Signed` — расширение знака из ширины
параметра; `Bitmask` накладывается до знакового расширения; `I=1` включает обратную
конверсию (`factor / (значение + offset)`); иначе `значение * factor + offset`.

Вывод — CSV: колонка времени в секундах и по колонке на параметр. Регистрация DDDID
выполняется при старте: неудача любого шага (сессия/очистка/определение DID)
останавливает сбор с явной ошибкой. Остановка — Ctrl+C: потоки корректно завершаются,
хвост буфера сбрасывается в файл.

---

## Известные ограничения

* **Packed VBF не поддерживается** — образы с `data_format_identifier != 0` отвергаются
  до любой записи (анпакера нет).
* **VBF ниже версии 2** отклоняется при разборе: у v1 нет проверяемых блочных CRC.
* Найденный `pin`-перебором ключ — коллизия SecurityAccess, а не заводской PIN.
* `flash` после начала стирания неотменяем (см. выше).
* **Машинного вывода (`--json`) пока нет** — команды печатают человекочитаемый текст;
  для парсинга используйте `script` с `expect` и коды выхода по классу ошибки.
* **Нативных циклов/свипов в `script` нет** — перебор делается внешним циклом по `--var`.
* Монитор и активные команды не сосуществуют в одном процессе (один J2534-клиент):
  захват шины во время операции встроен только в `recon-capture`.
