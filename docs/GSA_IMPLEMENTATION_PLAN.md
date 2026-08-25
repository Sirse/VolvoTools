# GatewayStateAccess (GSA) — план реализации в VolvoTools

## Статус реверса — ПОДТВЕРЖДЁН БИНАРЁМ (SDA 4.7.0.2, `ProtocolHandlerSWDL15765.dll`)

Реверс завершён (Ghidra, verified_static). Полный отчёт:
`D:\VIBE\VolvoSBLs\work\reverse\sda\SDA_SWDL_REVERSE.md`.

### Таблица RID SWDL (все совпали с кодом)

| UDS            | RID    | Операция                     | Уже в коде                                     |
|----------------|--------|------------------------------|------------------------------------------------|
| `31 01 03 00`  | 0x0300 | **GatewayStateAccess (start)** | `Gateway.hpp` (гипотеза 0x0300 — ВЕРНА)      |
| `31 01 03 01`  | 0x0301 | ActivateSBL                  | `startRoutine` (UDSProtocolCommonSteps.cpp:698)|
| `31 01 03 04`  | 0x0304 | CheckValidApplication        | `checkValidApplication` (:740)                 |
| `31 01 FF 00`  | 0xFF00 | EraseMemory                  | `eraseFlash` (:86)                             |
| `31 01 FF 01`  | 0xFF01 | CheckProgrammingDependencies | `checkProgrammingDependencies` (:716)          |

Источники литералов: RID 0x0301/0x0304/0xFF00/0xFF01 — `FUN_1101f3a0` (switch тип→hex-строка
`"31010301"`/`"31010304"`/`"3101FF00"`/`"3101FF01"`). RID 0x0300 GSA — `FUN_11021070`
(построение массива байт, immediate `MOV ECX,imm; CALL __vbaUI1I2; store`).

### GatewayStateAccess — точный формат (`FUN_11021070`, три подфункции)

| Подфункция          | Байты запроса                          | mode |
|---------------------|----------------------------------------|------|
| **start**           | `31 01 03 00 <targetAddr> <stateByte>` | 0    |
| **stop**            | `31 02 03 00`                          | 1    |
| **requestResults**  | `31 03 03 00`                          | 2    |

- `31` = RoutineControl SID; `01/02/03` = start/stop/requestRoutineResults; `03 00` = RID 0x0300.
- **start несёт 2 байта option-record**: `[targetAddr]` `[stateByte]`.
  - `targetAddr` = адрес целевого ECU (`param_4 & 0xFF` в `FUN_11047250`; для FLR = `0xE0`,
    для FSM = `0x15`).
  - `stateByte` = значение gateway-state, читается хелпером `(*this+0x40)(targetAddr)` перед
    отправкой (в `FUN_11047250`: `local_70 = (byte)result`). Точное значение — снять с живого
    фрейма (см. §"осталось").
- Ответ: положительный RoutineControl `71 ...` с routineStatusRecord; статус завершения
  вычитывается из record (`FUN_11020f60`, ветка «Routine completion status»). Отрицательный —
  `7F 31 <NRC>` (обрабатываются `0x7F`, responsePending `0x78`).

### ПОТОК достижения цели через шлюз (`FUN_11047250` = SendStartGatewayStateAccess)

Строго по бинарю:
1. Резолв шины/CANId цели из `SDA.XML` (`.//ModelGroup/Collection/Bus[@BusType='…']`,
   `.//Collection[@Name='Nodes']/Node[@Address='…']`).
2. Прочитать gateway-state байт: `(*this+0x40)(targetAddr)`.
3. **GSA start**: `31 01 03 00 <targetAddr> <stateByte>` на CANId цели.
4. **SecurityAccess-разблокировка цели** (`(*this+0x180)`; ошибка «Failed to unlock ECU
   [Address 0x…]»).
5. Дальше обычный SWDL (download SBL → ActivateSBL → …).

→ **Гипотеза FSM(0x15)→FLR(0xE0)@CANId 764 подтверждена топологией**: FLR — субнода за FSM
на общем диаг-CANId 764 (`sda_decoded.xml`: `Node Address="E0" CANIdentifier="764"` +
`SM01 - ECU Specific Subnode #01`). GSA переводит шлюз в состояние, где Unlock+ActivateSBL
доходят до FLR. Без GSA — шлюз не маршрутизирует, ECU акает, но управление не передаётся
(наш bench ack-noop).

### Осталось снять с ЖИВОГО фрейма (не блокирует реализацию, кодек параметризован)

1. Точное значение/семантика `stateByte` (байт [5] в start) — константа состояния или
   производная от прочитанного `(*this+0x40)`. По коду читается ДО отправки; снять из трассы.
2. Точный layout routineStatusRecord в ответе (какой байт = completion-status; код смотрит
   индекс 4 варианта-массива).
3. Позиция GSA относительно сессии: один раз на сессию/цель, до Unlock (по коду — да).

> RID и подфункции — ТВЁРДО (0x0300, 01/02/03). Осталась только калибровка одного option-байта
> и парсинга ответа — снимается одним прогоном `gateway-state` на стенде (Этап 0).

---

## Текущий GAP в коде

- `Gateway.hpp/.cpp` — кодек `sdaRoutineRequest` / `validateRoutineControlResponse` /
  `resolveGatewayRoute` / `SdaRoutine` **есть, но мёртв**: вызывается только из
  `tests/CommonProtocolTests.cpp`. Продакшн-путь его не трогает.
- `resolveGatewayRoute` — заглушка: `(void)targetEcuId`, возвращает только endpoint,
  `subnetwork`/`subnodeAddress` всегда 0. → должен возвращать `targetAddr` (адрес цели) для
  option-record и CANId шлюза.
- Флешер таргетит один `_canId` напрямую (`UDSFlasher.cpp:134`), без шага «перевести шлюз».
- `#include <common/Gateway.hpp>` в `UdsCommands.cpp:9` — неиспользуемый.
- `kGsaRid = 0x0300` теперь можно зашить КОНСТАНТОЙ (подтверждено бинарём).

---

## План реализации

### Этап 0 — GSA как ручная команда диага (можно СЕЙЧАС; калибрует §"осталось")

Даёт стенд для эксперимента и снятия трассы, не трогая флешер.

**VolvoDiag `gateway-state` subcommand** (в `CliParser.cpp` рядом с прочими UDS-командами):
```
volvodiag gateway-state --platform <p> --gateway <fsmCanId|0x764> --target <addr|0xE0> \
    [--state <hexbyte>] [--stop] [--results] [--yes]
```
- RID зашит `0x0300`; подфункция из флага (`start` по умолчанию / `--stop` / `--results`).
- `--target` → байт `targetAddr` в option-record; `--state` → байт `stateByte` (если не задан —
  прочитать через будущий хелпер gateway-state read, либо оставить 0 для первого снятия).
- Реализация в `UdsCommands.cpp`: открыть канал на `--gateway` CANId →
  `sdaRoutineRequest(subfn, 0x0300, {targetAddr, stateByte})` → `UDSRequest::process` →
  `validateRoutineControlResponse`. Печатать сырой ответ (для калибровки routineStatusRecord).
- Обязательный `--yes` (как `wake --teardown`): state-changing запрос к шлюзу.

Так снимается реальный GSA-обмен и калибруются §"осталось" п.1–2 без Ghidra.

### Этап 1 — достроить `resolveGatewayRoute`

- Заполнять `route.subnodeAddress = targetAddr` (адрес цели, напр. 0xE0), `route.endpoint.canId`
  = CANId шлюза (764) из топологии `data.yaml`/конфига по `targetEcuId`. Сейчас параметр
  игнорируется (`(void)targetEcuId`).
- `route.subnetwork` — если из трассы окажется, что `stateByte` кодирует subnet, положить сюда;
  иначе оставить 0.
- Юнит-тест в `CommonProtocolTests.cpp`: target `0xE0` → endpoint CANId 764, subnode 0xE0.

### Этап 2 — GSA-шаг в конечном автомате флешера

`UDSFlasher.cpp`, `hfsm2` FSM. По бинарю GSA идёт **до Unlock/Authorize** цели:

1. Добавить `struct EnterGateway` в `PeerRoot<Composite<...>>` **перед `Authorize`**.
2. Цепочка `plan.change<...>`: `… → EnterGateway → Authorize → LoadBootloader → …`.
3. Метод `enterGateway()` в `UDSFlasherImpl`:
   - `resolveGatewayRoute(config, ecuId, route)`; если false (цель — прямой ECU, без шлюза:
     P1/P2 и большинство P3) → пропустить шаг.
   - иначе `sdaRoutineRequest(SubFunction::start, 0x0300, {route.subnodeAddress, stateByte})`
     на `route.endpoint.canId`; проверить ответ; при ошибке `setFailed("GatewayStateAccess failed")`.
   - `stateByte`: по калибровке Этапа 0 (константа или чтение gateway-state).
4. Симметрично `EnterGateway`-teardown (GSA `31 02 03 00` stop) на выходе/ошибке, если трасса
   покажет, что SDA закрывает состояние (в коде есть `SendStopGatewayStateAccess`).
5. `kGsaRid = 0x0300` — константа в `Gateway.hpp`.

### Этап 3 — тесты и чистка

- Задействовать `#include <common/Gateway.hpp>` (Этап 0) или убрать из `UdsCommands.cpp`.
- `sdaRoutineRequest`/`validateRoutineControlResponse`: добавить кейсы GSA start(`31 01 03 00`)/
  stop(`31 02 03 00`)/results(`31 03 03 00`).
- Интеграционный тест FSM: `EnterGateway→Authorize→LoadBootloader` через моки каналов.

---

## Порядок

1. **Этап 0** (CLI-команда) — не блокируется; калибрует stateByte + парсинг ответа на стенде.
2. **Этапы 1–2** — маршрутизация (targetAddr в option-record) и FSM-шаг GSA→Unlock→SBL.
3. **Этап 3** — тесты, чистка.

RID и формат GSA — **подтверждены** (0x0300, `31 01 03 00 <targetAddr> <stateByte>`). Единственная
оставшаяся калибровка (значение stateByte, layout routineStatusRecord) снимается прогоном
`gateway-state` на стенде и не блокирует параметризованную реализацию.

## Гипотеза для проверки на стенде (FSM→FLR)

Наш прежний bench «`31 01 03 01 <addr>` → ack-noop» объясняется отсутствием GSA-préusловия.
Проверить последовательность на CANId 764: `31 01 03 00 E0 <state>` (GSA→FLR) → SecurityAccess →
`31 01 03 01 <addr>` (ActivateSBL). Ожидание: активация доходит до FLR (или до FSM-таргета при
`targetAddr=15`), а не акается впустую.
