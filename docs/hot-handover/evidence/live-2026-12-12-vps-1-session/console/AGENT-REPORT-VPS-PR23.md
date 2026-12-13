# Отчёт локального агента: прогон PR #23 на VPS, 2026-12-12 (MSK)

Код: `ecef1a1` (ветка `claude/hot-handover-any-session-count-179709984118785`, detached), рабочая копия чистая.
Образ пересобран: `image telegram-bot-api:hh-test built from commit ecef1a134acd3b0936d69f40257faf9f2bce5c18`.
Прошлые результаты на VPS перенесены в `/root/handover-data-prev-20261212`. Последний вход бота T до этого прогона —
2026-12-12 00:59 (более 22 ч назад); шаг 4 — единственный вход.

| Шаг | Итог | Время |
|---|---|---|
| server-build | собран | 22:37–23:24 |
| server-offline | PASS (`selftest: ALL OK 171 checks`, `DRY: ALL OK (9 scenarios)`), действий агента 0 | 23:24–23:31 |
| server-hot-1-session (`--manual-every=1 --count=10`, бот T с session_count = 0, без TDLIB_TEST_SESSION_COUNT) | **PASS** | 23:31–23:43 |

server-hot-1-session:
- каждая из 10 передач: `Skip temporary key for the next TDLib instance of bot 1000000001: session_count is 0` (10 строк,
  L8 в сводке); `Prepared temporary key` (L1) 0, `Failed to prepare temporary key` (L2) 0, `Change session_count` 0;
- cut 0,138–0,204 с, переключение 0,139–0,205 с после L0; переход запросов 10 из 10 `connected`, 0,29–0,56 с после L4
  (p50 0,298);
- пауза запросов p50 0,116 с, max 0,175 с; пауза обновлений p50 0,155 с, max 0,421 с;
- посты: 0 потерь, 0 дублей, 0 инверсий; 214 update_id; 10/10 sendVideo по URL после cut; 0 упавших запросов;
- ручные действия: k=0–10, все получены (44 события: m, b, блокировка, разблокировка): m<k> NOW+0,76…1,10 с
  (L4+0,30…0,70), b<k> NOW+2,80…3,23, блокировка NOW+3,75…4,09, разблокировка NOW+5,97…6,45;
- `AUTH_KEY_`, `Logging out`, `Destroy auth key` в `server.log`: 0. В `server-logout.log` только строки штатного logOut в
  конце прогона (`Logging out by user request`, `Logging out`, `Destroy auth key`); `end: logOut ... OK in 0.159 s`.
