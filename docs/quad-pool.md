# Multi-Pool (8 пулов)

Режим `poolMode = 2` (в UI «Multi Pool (8)») добавлен рядом с
`Failover` (0) и `Dual Pool` (1). Восемь пулов подключены одновременно,
задания распределяются по весам пулов (smooth weighted round-robin).
Вес `0` = пул подключён, но работу не получает; если все веса нулевые,
вся работа уходит первому живому пулу.

**`MAX_POOLS = 8`** в `main/stratum/stratum_manager.h`. Константа обязана
оставаться степенью двойки: 12 аксессоров в `StratumManager` используют
маскирование `pool & (MAX_POOLS - 1)`.

Статистика, сложность, ping и проверка coinbase ведутся отдельно для каждого
пула. Settings, главный дашборд и страница **Swarm** показывают все 8 пулов.

## Архитектура

- `main/nvs_config.h` — таблицы `POOL_*_KEY[8]` с NVS-ключами для слотов 0..7
  (0 = primary, 1 = fallback, 2..7 = `stratum_p2_*` … `stratum_p7_*`,
  `sv2p2_*` … `sv2p7_*`, `cb_p2_*` … `cb_p7_*`, `pool_w0` … `pool_w7`).
  Все ключи ≤15 символов (лимит NVS). Индексированные аксессоры
  (`getStratumURLAt`, `setPoolWeight`, `getCoinbaseVerifyMode`, …) работают
  с этими таблицами через `normPool()`; невалидный индекс → primary.
- `StratumManagerQuadPool` — 8 задач stratum + 8 ping-задач, массивы и циклы
  до `MAX_POOLS`, `getNumPools() = MAX_POOLS`.
- `create_jobs_task.cpp/.h`, `create_jobs_sv2.cpp` — слоты `miningInfo`
  и SV2-holders на `MAX_POOLS`.
- `handler_v2_settings.cpp` / `handler_v2_dashboard.cpp` — GET/PATCH и
  обогащение данными по `MAX_POOLS` пулам.
- Веб-панель: вкладки пулов 3..8 генерируются `@for` по `extraPoolIndexes`
  (`edit.component.html`/`.ts`), тултипы и Swarm тоже динамические.
- `CONFIG_LWIP_MAX_SOCKETS=32` и `CONFIG_LWIP_MAX_ACTIVE_TCP=32` в
  `sdkconfig.defaults`: 8 пулов + HTTP/mDNS/SNTP/Discord/Influx/WS.

## Включение

1. Settings → **Pool Mode → Multi Pool (8)**.
2. Заполнить вкладки пулов 1–8 и вес каждого (по умолчанию `25` у всех —
   это 12.5% на пул, веса относительные).
3. Сохранить и **перезагрузить** — менеджер пулов и тип задач (V1/SV2)
   создаются при старте. Смена `protocol` без ребута не меняет тип уже
   созданной задачи: V1-задача будет стучаться в SV2-порт и получать
   `Connection reset by peer`.

## Прошивка

Таблица разделов не меняется, поэтому достаточно OTA по сети
(USB не требуется):

```bash
curl -X POST --data-binary @esp-miner-NerdQAxe++.bin http://<IP>/api/system/OTA
# после ребута:
curl -X POST --data-binary @www.bin http://<IP>/api/system/OTAWWW
curl -X POST http://<IP>/api/system/restart
```

Либо штатный веб-интерфейс: Danger Zone → Manual Firmware Upload /
Manual WWW Upload.

## Откат

`POST /api/system/OTA` пишет приложение в соседний OTA-раздел, не затирая
текущую прошивку; `www.bin` перезаписывается на месте, поэтому его надо
сохранять. Готовый эталон 4-пульной версии — нетронутый релиз
https://github.com/skleptik/ESP-Miner-NerdQAxePlus/releases/tag/v1.1.2-quad
и каталог `rollback/` в снимке настроек. Перед откатом верните `poolMode`
в значение, совместимое с числом пулов старой прошивки (4).

## Сборка

```bash
export BOARD=NERDQAXEPLUS2   # или NERDQAXEPLUS
./docker/idf.sh set-target esp32s3
./docker/idf.sh build
cd main/http_server/axe-os && npm ci && npm run build
```
