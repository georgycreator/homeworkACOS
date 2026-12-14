#!/usr/bin/env bash
# run_tests.sh — автоматические проверки IDZ5 (сервер + клиенты по UDP на localhost).
# Нужны: bash, gcc/make (сборка), python3 (тесты garbage/bad_shots/restart_addr/rst).
#
# Использование:  ./scripts/run_tests.sh [имя_теста ...]     (без аргументов — все)
# Предварительно: make   (или cmake --build build)
# Каждый тест поднимает свой сервер на свободном порту (--port 0), поэтому
# тесты не мешают друг другу и работающим программам. Рабочие файлы — в mktemp-каталоге.
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
BIN="${IDZ5_BIN:-$ROOT/build}"     # IDZ5_BIN=build-asan — прогнать тесты на другой сборке
CASES="$ROOT/scripts/cases"
WORK=$(mktemp -d /tmp/idz5_tests.XXXXXX)
TOOL="$ROOT/tests/udp_tool.py"
PASS=0; FAIL=0; PIDS=()

for exe in idz5_server idz5_side idz5_artillery idz5_observer; do
    [ -x "$BIN/$exe" ] || { echo "Не найден $BIN/$exe — сначала соберите проект (make)"; exit 2; }
done

cleanup() { [ ${#PIDS[@]} -gt 0 ] && kill -9 "${PIDS[@]}" 2>/dev/null; rm -rf "$WORK"; }
trap cleanup EXIT

ok()  { echo "    [OK]   $1"; PASS=$((PASS+1)); }
bad() { echo "    [FAIL] $1"; FAIL=$((FAIL+1)); }
check() { local d=$1; shift; if "$@" >/dev/null 2>&1; then ok "$d"; else bad "$d"; fi; }
has()  { grep -q -- "$2" "$1"; }                 # файл содержит текст
hasnt(){ ! grep -q -- "$2" "$1"; }

# ---- вспомогательные функции ------------------------------------------------

# start_server DIR CONF [ключи сервера...]  -> SP, PORT
start_server() {
    local dir=$1 conf=$2; shift 2
    mkdir -p "$dir"; rm -f "$dir/port"
    "$BIN/idz5_server" --port 0 --port-file "$dir/port" --log "$dir/srv.log" --quiet "$@" "$conf" >"$dir/srv.out" 2>&1 &
    SP=$!; PIDS+=("$SP")
    for _ in $(seq 1 50); do [ -s "$dir/port" ] && break; sleep 0.1; done
    PORT=$(cat "$dir/port" 2>/dev/null)
}
# start_client DIR ИМЯ ПРОГРАММА [ключи...]  -> CP
start_client() {
    local dir=$1 name=$2 prog=$3; shift 3
    "$BIN/$prog" -s 127.0.0.1 -p "$PORT" --quiet --log "$dir/$name.log" "$@" >"$dir/$name.out" 2>&1 &
    CP=$!; PIDS+=("$CP")
}
# start_all DIR -> запускает 2 государства, 2 подразделения (PID в SA SB GA GB)
start_all() {
    local d=$1
    start_client "$d" sideA idz5_side -r A;      SA=$CP
    start_client "$d" sideB idz5_side -r B;      SB=$CP
    start_client "$d" gunA  idz5_artillery -r A; GA=$CP
    start_client "$d" gunB  idz5_artillery -r B; GB=$CP
}
# wait_exit PID СЕКУНДЫ -> код завершения или 124 при таймауте
wait_exit() {
    local pid=$1 t=$2 i=0
    while kill -0 "$pid" 2>/dev/null; do
        sleep 0.1; i=$((i+1)); [ $i -ge $((t*10)) ] && return 124
    done
    wait "$pid" 2>/dev/null; return $?
}
alive() { kill -0 "$1" 2>/dev/null; }
# kill9 PID — убить без предупреждения и тихо «собрать» процесс (без сообщения bash «Killed»)
kill9() { kill -9 "$1" 2>/dev/null; { wait "$1"; } 2>/dev/null; }
# число тактов из итогового блока журнала сервера
ticks_of() { grep -m1 "Всего тактов:" "$1" | grep -oE "[0-9]+"; }
# значение поля из блока итогов: field FILE "Выстрелов всего" N-е вхождение
nth_num() { grep "$2" "$1" | sed -n "${3}p" | grep -oE "[0-9]+" | head -1; }
# сервер завершил моделирование штатно и все клиенты вышли с кодом 0
all_exit_ok() {
    local rc=0 p
    wait_exit "$SP" 60; [ $? -eq 0 ] || { echo "server rc != 0"; rc=1; }
    for p in "$@"; do wait_exit "$p" 10; [ $? -eq 0 ] || { echo "client $p rc != 0"; rc=1; }; done
    return $rc
}

# ---- тесты ------------------------------------------------------------------

# Режим tick_ms=0: полная итоговая сводка (выстрелы, попадания, промахи, уничтоженные цели,
# остатки и расход боезапаса, потери, вердикт, число тактов) сравнивается с эталоном,
# полученным на исходной реализации IDZ3 (tests/golden/*.sums, см. tests/make_golden.sh).
# Если сам IDZ3 даёт разные итоги (гонка процессов), в эталоне записаны все наблюдавшиеся
# варианты, и IDZ5 должен совпасть с одним из них.
golden_match() {   # golden_match КАНДИДАТ ЭТАЛОН -> номер совпавшего варианта (или код 1)
    awk -v cand="$1" 'BEGIN { while ((getline l < cand) > 0) c = c l "\n" }
        /^---$/ { n++; if (b == c) { print n; found = 1; exit } b = ""; next }
        { b = b $0 "\n" } END { exit found ? 0 : 1 }' "$2"
}
t_lockstep_cases() {
    echo "== T1. Режим tick_ms=0: полная сводка совпадает с эталоном IDZ3"
    local g c
    for g in "$ROOT"/tests/golden/*.sums; do
        c=$(basename "$g" .sums)
        local d="$WORK/lock_$c"; mkdir -p "$d"
        sed -E 's/^tick_ms=.*/tick_ms=0/; /^log=/d' "$CASES/$c.conf" > "$d/c.conf"
        grep -q '^tick_ms' "$d/c.conf" || echo "tick_ms=0" >> "$d/c.conf"
        start_server "$d" "$d/c.conf"; start_all "$d"
        if all_exit_ok $SA $SB $GA $GB >/dev/null 2>&1; then
            "$ROOT/tests/summary.sh" "$d/srv.log" > "$d/new.sum"
            local variants; variants=$(grep -c '^---$' "$g")
            if v=$(golden_match "$d/new.sum" "$g"); then
                ok "$c: совпал вариант $v из $variants (тактов $(grep ТАКТОВ "$d/new.sum" | cut -d' ' -f2))"
            else bad "$c: сводка не совпала ни с одним эталонным вариантом ($variants)"; diff "$d/new.sum" <(sed '/^---$/q' "$g") | head -6; fi
        else bad "$c: участники завершились с ошибкой"; fi
    done
}

# Инварианты из ТЗ, проверяемые по итоговой статистике сервера.
t_invariants() {
    echo "== T2. Инварианты: выстрелы = попадания + промахи, нет отрицательных значений"
    local d="$WORK/inv"; mkdir -p "$d"
    sed -E 's/^tick_ms=.*/tick_ms=0/; /^log=/d' "$CASES/case1.conf" > "$d/c.conf"
    start_server "$d" "$d/c.conf"; start_all "$d"; all_exit_ok $SA $SB $GA $GB >/dev/null 2>&1
    local i
    for i in 1 2; do
        local shots hits miss
        shots=$(grep "Выстрелов всего" "$d/srv.log" | sed -n "${i}p" | grep -oE "[0-9]+" | head -1)
        hits=$(grep "Попаданий:" "$d/srv.log" | sed -n "${i}p" | grep -oE "[0-9]+" | sed -n 1p)
        miss=$(grep "Попаданий:" "$d/srv.log" | sed -n "${i}p" | grep -oE "[0-9]+" | sed -n 2p)
        [ "$shots" -eq $((hits+miss)) ] && ok "сторона $i: $shots = $hits + $miss" || bad "сторона $i: $shots != $hits + $miss"
    done
    check "нет отрицательных чисел в итогах" hasnt "$d/srv.log" ": -[0-9]"
    check "не более одного выстрела за такт (нет отклонений dup)" hasnt "$d/srv.log" "второй выстрел"
}

t_realtime_observer() {
    echo "== T3. Бой в реальном времени, наблюдатель видит полную картину"
    local d="$WORK/rt"; mkdir -p "$d"
    start_server "$d" "$CASES/case1.conf"
    start_client "$d" obs idz5_observer; local OB=$CP
    start_all "$d"
    all_exit_ok $SA $SB $GA $GB $OB && ok "все завершились с кодом 0" || bad "ненулевой код завершения"
    check "наблюдатель получил итоги" has "$d/obs.log" "ИТОГИ IDZ5"
    check "наблюдатель видит выстрелы обеих сторон" has "$d/obs.log" "АРТИЛЛЕРИЯ Южная"
    check "наблюдатель видит карты территорий" has "$d/obs.log" "Территория A"
    check "государство видит только свою территорию" hasnt "$d/sideA.log" "Территория B"
    check "подразделение не видит карт" hasnt "$d/gunA.log" "Территория"
}

t_observers_dynamic() {
    echo "== T4. Наблюдатели подключаются и отключаются во время боя"
    local d="$WORK/obsdyn"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"
    start_client "$d" o1 idz5_observer; local O1=$CP
    sleep 1.5; kill9 "$O1"                                  # внезапное отключение
    start_client "$d" o2 idz5_observer; local O2=$CP          # поздний наблюдатель
    start_client "$d" o3 idz5_observer; local O3=$CP
    sleep 1.5; kill -TERM "$O3"                               # штатное отключение по сигналу
    all_exit_ok $SA $SB $GA $GB $O2 && ok "бой завершился штатно, все участники и o2 вышли с кодом 0" || bad "сбой"
    check "сервер сообщил о 3 подключениях наблюдателей" test "$(grep -c 'Подключён observer' "$d/srv.log")" -eq 3
    check "поздний наблюдатель получил заголовок журнала" has "$d/o2.log" "СТАРТ IDZ5"
    check "поздний наблюдатель получил историю уже прошедших событий" has "$d/o2.log" "ранее (последние"
    check "в истории есть выстрелы, сделанные до его подключения" has "$d/o2.log" "\[такт [0-9]\]"
    check "поздний наблюдатель получил текущее состояние" has "$d/o2.log" "Текущее состояние"
    check "бой дошёл до лимита тактов" test "$(ticks_of "$d/srv.log")" = 80
}

t_reconnect() {
    echo "== T5. Отключение и возврат участников (kill -9): сервер на паузе и продолжает"
    local d="$WORK/recon"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf" --grace 20; start_all "$d"
    start_client "$d" obs idz5_observer; local OB=$CP
    sleep 2; kill9 "$GA"; sleep 1.5
    check "сервер жив и на паузе" alive "$SP"
    check "пауза записана в журнале" has "$d/srv.log" "gun-A отключился"
    start_client "$d" gunA2 idz5_artillery -r A; local GA2=$CP
    sleep 1.5; kill9 "$SB"; sleep 1
    start_client "$d" sideB2 idz5_side -r B; local SB2=$CP
    all_exit_ok $SA $GB $GA2 $SB2 $OB && ok "бой завершён, оставшиеся и вернувшиеся вышли с кодом 0" || bad "сбой"
    check "возобновление после gun-A" has "$d/srv.log" "Участник gun-A вернулся"
    check "возобновление после side-B" has "$d/srv.log" "Участник side-B вернулся"
    check "все 80 тактов отыграны" test "$(ticks_of "$d/srv.log")" = 80
    check "вернувшееся подразделение получило своё состояние с сервера" has "$d/gunA2.log" "состояние генератора восстановлено"
    check "наблюдатель видел паузу" has "$d/obs.log" "приостановлено"
}

t_server_sigint() {
    echo "== T6. Остановка сервера (SIGINT): все клиенты завершаются корректно"
    local d="$WORK/sigint"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"
    start_client "$d" obs idz5_observer; local OB=$CP
    sleep 2; kill -INT "$SP"
    local bad_rc=0 p
    for p in $SA $SB $GA $GB $OB; do wait_exit "$p" 10; [ $? -eq 0 ] || bad_rc=1; done
    [ $bad_rc -eq 0 ] && ok "все 5 клиентов вышли с кодом 0" || bad "клиент завис или вышел с ошибкой"
    wait_exit "$SP" 10; [ $? -eq 0 ] && ok "сервер вышел с кодом 0" || bad "сервер вышел с ошибкой"
    check "клиенты получили причину завершения" has "$d/gunA.log" "прерывание оператором"
}

t_server_kill9() {
    echo "== T7. Сервер убит без предупреждения (SIGKILL): клиенты не зависают"
    local d="$WORK/kill9"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"
    sleep 1.5; kill9 "$SP"
    local p ok_all=1 rc
    for p in $SA $SB $GA $GB; do wait_exit "$p" 10; rc=$?; [ $rc -eq 2 ] || ok_all=0; done
    [ $ok_all -eq 1 ] && ok "клиенты вышли с кодом 2 («сервер недоступен»)" || bad "клиент завис или код не 2"
}

t_duplicate_role() {
    echo "== T8. Занятая роль не принимается, бой не нарушается"
    local d="$WORK/dup"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"; sleep 1
    start_client "$d" dup idz5_artillery -r A; local DP=$CP
    wait_exit "$DP" 5; [ $? -eq 1 ] && ok "дубликат gun-A получил отказ (код 1)" || bad "дубликат не отклонён"
    check "сообщение «роль уже занята»" has "$d/dup.log" "уже занята"
    all_exit_ok $SA $SB $GA $GB && ok "основной бой завершился штатно" || bad "бой нарушен"
}

t_garbage() {
    echo "== T9. Мусор и некорректные датаграммы не ломают сервер"
    local d="$WORK/garbage"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"; sleep 0.8
    python3 "$TOOL" garbage 127.0.0.1 "$PORT" > "$d/tool.out" 2>&1
    check "клиент-диверсант отработал все сценарии" has "$d/tool.out" "GARBAGE_DONE"
    check "команда до HELLO и неизвестная роль получили ERR" test "$(grep -c '^before-hello: ERR\|^bad-role: ERR' "$d/tool.out")" -eq 2
    check "DATA от неизвестного адреса получила RST" has "$d/tool.out" "unknown-session RST: ERR"
    check "сервер жив после мусора" alive "$SP"
    all_exit_ok $SA $SB $GA $GB && ok "бой завершён штатно" || bad "бой нарушен"
    check "некорректные датаграммы отброшены и учтены" has "$d/srv.log" "некорректная датаграмма"
    check "нарушители отключены" has "$d/srv.log" "Отключён"
    check "ticks = 80" test "$(ticks_of "$d/srv.log")" = 80
}

t_bad_shots() {
    echo "== T10. Сервер отклоняет некорректные выстрелы и ничего не списывает"
    local d="$WORK/shots"; mkdir -p "$d"
    sed -E 's/^tick_ms=.*/tick_ms=0/; /^log=/d' "$CASES/case1.conf" > "$d/c.conf"
    start_server "$d" "$d/c.conf"
    start_client "$d" sideA idz5_side -r A; local SA_=$CP
    start_client "$d" sideB idz5_side -r B; local SB_=$CP
    start_client "$d" gunB idz5_artillery -r B; local GB_=$CP
    sleep 0.3
    # «Ручное» огневое подразделение A: шлёт заведомо плохие запросы, затем один хороший.
    python3 "$TOOL" badshots 127.0.0.1 "$PORT" > "$d/manual.out" 2>&1 &
    local MP=$!; PIDS+=("$MP")
    wait_exit "$SP" 30; [ $? -eq 0 ] && ok "сервер завершился штатно" || bad "сервер завершился с ошибкой"
    check "тяжёлый залп раньше срока отклонён сервером" has "$d/srv.log" "раньше срока"
    check "неверный вид снаряда отклонён" has "$d/srv.log" "неверные аргументы"
    check "координаты вне поля отклонены" has "$d/srv.log" "координаты вне территории"
    # дубликат: либо «второй выстрел», либо «опоздание» (если такт успел закрыться) — важно, что он не исполнен
    check "второй выстрел в такте отклонён" has "$d/srv.log" "второй выстрел за один такт\\|опоздание"
    check "выстрел «из будущего» отклонён" has "$d/srv.log" "опоздание\|вне фазы"
    check "на такте 0 принят ровно один выстрел A" test "$(grep -c '^\[АРТИЛЛЕРИЯ Северная\] \[такт 0\]' "$d/srv.log")" -eq 1
    kill -9 $SA_ $SB_ $GB_ $MP 2>/dev/null
}

t_absent_timeout() {
    echo "== T11. Участник не вернулся: сервер завершается по --grace с кодом 1"
    local d="$WORK/absent"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf" --grace 2; start_all "$d"
    sleep 1.5; kill9 "$GA"
    wait_exit "$SP" 15; local rc=$?
    [ $rc -eq 1 ] && ok "сервер вышел с кодом 1" || bad "код сервера $rc (ожидался 1)"
    check "причина записана в журнале" has "$d/srv.log" "не вернулся"
    local p okc=1; for p in $SA $SB $GB; do wait_exit "$p" 10; [ $? -eq 0 ] || okc=0; done
    [ $okc -eq 1 ] && ok "оставшиеся клиенты завершились корректно" || bad "клиент завис"
}

t_hung_client() {
    echo "== T12. Зависший клиент (SIGSTOP): отключение по --reply-timeout в обоих режимах"
    local mode conf
    for mode in lockstep realtime; do
        conf="$CASES/net_lockstep_long.conf"; [ $mode = realtime ] && conf="$CASES/net_long.conf"
        local d="$WORK/hung_$mode"; mkdir -p "$d"
        start_server "$d" "$conf" --reply-timeout 800 --grace 20; start_all "$d"
        sleep 0.8; kill -STOP "$GA"
        sleep 2.5
        check "[$mode] сервер отключил зависшего gun-A" has "$d/srv.log" "gun-A не отве"
        check "[$mode] сервер жив и на паузе" alive "$SP"
        kill9 "$GA"
        start_client "$d" gunA2 idz5_artillery -r A; local GA2=$CP
        sleep 1.5
        check "[$mode] бой возобновлён после замены подразделения" has "$d/srv.log" "ВОЗОБНОВЛЕНИЕ"
        kill -INT "$SP"
        all_exit_ok $SA $SB $GB $GA2 && ok "[$mode] после остановки сервера все завершились с кодом 0" || bad "[$mode] сбой"
    done
}

# Точность возобновления: бой с отключениями подразделений даёт ТОЧНО ту же последовательность
# выстрелов и итог, что и бой без отключений (tick_ms=0, фиксированный seed).
t_resume_exact() {
    echo "== T15. Возобновление подразделений после kill -9 не меняет ход боя (точное состояние ГПСЧ)"
    local d1="$WORK/det_plain" d2="$WORK/det_kill"; mkdir -p "$d1" "$d2"
    start_server "$d1" "$CASES/net_det.conf"; start_all "$d1"
    all_exit_ok $SA $SB $GA $GB >/dev/null 2>&1 && ok "контрольный бой без отключений завершён" || bad "контрольный бой не завершён"

    start_server "$d2" "$CASES/net_det.conf" --grace 30; start_all "$d2"
    sleep 0.8; kill9 "$GA"; sleep 0.4
    start_client "$d2" gunA2 idz5_artillery -r A; local GA2=$CP
    sleep 0.8; kill9 "$GB"; sleep 0.4
    start_client "$d2" gunB2 idz5_artillery -r B; local GB2=$CP
    sleep 0.8; kill9 "$GA2"; sleep 0.3
    start_client "$d2" gunA3 idz5_artillery -r A; local GA3=$CP
    all_exit_ok $SA $SB $GA3 $GB2 >/dev/null 2>&1 && ok "бой с тремя отключениями завершён" || bad "бой с отключениями не завершён"
    check "отключения действительно были" test "$(grep -c 'ВОЗОБНОВЛЕНИЕ' "$d2/srv.log")" -ge 3
    local h1 h2
    h1=$(grep -E '^\[АРТИЛЛЕРИЯ|^  ->' "$d1/srv.log" | md5sum | cut -d' ' -f1)
    h2=$(grep -E '^\[АРТИЛЛЕРИЯ|^  ->' "$d2/srv.log" | md5sum | cut -d' ' -f1)
    [ "$h1" = "$h2" ] && ok "последовательность всех выстрелов и исходов побитово совпадает" || bad "последовательности выстрелов различаются"
    "$ROOT/tests/summary.sh" "$d1/srv.log" > "$d1/s.txt"; "$ROOT/tests/summary.sh" "$d2/srv.log" > "$d2/s.txt"
    check "итоговые сводки совпадают" diff -q "$d1/s.txt" "$d2/s.txt"
}

# Много наблюдателей одновременно.
t_many_observers() {
    echo "== T16. 100 наблюдателей одновременно"
    local d="$WORK/many"; mkdir -p "$d"
    start_server "$d" "$CASES/case1.conf"
    local obs=() i
    for i in $(seq 1 100); do start_client "$d" o$i idz5_observer; obs+=("$CP"); done
    start_all "$d"
    all_exit_ok $SA $SB $GA $GB "${obs[@]}" && ok "бой завершён, все 100 наблюдателей вышли с кодом 0" || bad "сбой"
    check "сервер видел 100 наблюдателей" test "$(grep -c 'Подключён observer' "$d/srv.log")" -eq 100
}

t_startup_order() {
    echo "== T13. Клиенты можно запускать раньше сервера; --min-observers ждёт наблюдателя"
    local d="$WORK/order"; mkdir -p "$d"
    # Порт заранее неизвестен — берём фиксированный из диапазона и проверяем занятость.
    local port=$((30000 + RANDOM % 20000))
    for p in A B; do
        "$BIN/idz5_side" -s 127.0.0.1 -p $port -r $p --quiet --log "$d/side$p.log" --retries 100 --retry-ms 100 >/dev/null 2>&1 & PIDS+=($!); eval "S$p=$!"
        "$BIN/idz5_artillery" -s 127.0.0.1 -p $port -r $p --quiet --log "$d/gun$p.log" --retries 100 --retry-ms 100 >/dev/null 2>&1 & PIDS+=($!); eval "G$p=$!"
    done
    sleep 1
    "$BIN/idz5_server" --port $port --log "$d/srv.log" --quiet --min-observers 1 "$CASES/t_tick0.conf" >/dev/null 2>&1 & SP=$!; PIDS+=("$SP")
    sleep 1.5
    check "бой не начат без наблюдателя" hasnt "$d/srv.log" "СТАРТ\] Все участники"
    PORT=$port; start_client "$d" obs idz5_observer; local OB=$CP
    all_exit_ok $SA $SB $GA $GB $OB && ok "после подключения наблюдателя бой прошёл штатно" || bad "сбой"
}

# Транспортный слой отдельно: тысячи строк в обе стороны при потерях, дублях и перестановках.
t_transport() {
    echo "== T17. Транспортный слой: 20 % потерь, 10 % дублей, 15 % перестановок"
    local d="$WORK/transport"; mkdir -p "$d"
    [ -x "$BIN/net_selftest" ] || make -C "$ROOT" BUILD="$BIN" "$BIN/net_selftest" >/dev/null 2>&1
    if [ -x "$BIN/net_selftest" ]; then
        "$BIN/net_selftest" > "$d/self.out" 2>&1
        check "все строки доставлены ровно один раз и по порядку" has "$d/self.out" "NET_SELFTEST_OK"
        grep -E "датаграмм:" "$d/self.out" | sed 's/^/    /'
        # Граничный случай: счётчик датаграмм переходит через 2^32 прямо во время передачи.
        "$BIN/net_selftest" 800 15 10 15 4294967200 > "$d/wrap.out" 2>&1
        check "нумерация корректно переходит через 2^32" has "$d/wrap.out" "NET_SELFTEST_OK"
    else bad "net_selftest не собран (make selftest)"; fi
}

# Сеть с потерями: итог боя в режиме tick_ms=0 детерминирован и обязан совпасть с эталоном.
t_lossy_network() {
    echo "== T18. Бой по ненадёжной сети (потери 20 %, дубли 10 %, перестановки 15 %) даёт тот же итог"
    local c
    for c in case1 case_types case3_area; do
        local d="$WORK/lossy_$c"; mkdir -p "$d"
        sed -E 's/^tick_ms=.*/tick_ms=0/; /^log=/d' "$CASES/$c.conf" > "$d/c.conf"
        grep -q '^tick_ms' "$d/c.conf" || echo "tick_ms=0" >> "$d/c.conf"
        export IDZ5_NET_FAULTS="loss=20,dup=10,reorder=15,seed=3"
        start_server "$d" "$d/c.conf" --rto 15 --reply-timeout 20000
        start_client "$d" obs idz5_observer --rto 15; local OB=$CP
        start_client "$d" sideA idz5_side -r A --rto 15;      SA=$CP
        start_client "$d" sideB idz5_side -r B --rto 15;      SB=$CP
        start_client "$d" gunA  idz5_artillery -r A --rto 15; GA=$CP
        start_client "$d" gunB  idz5_artillery -r B --rto 15; GB=$CP
        local rc=0; wait_exit "$SP" 120 || rc=1
        for p in $SA $SB $GA $GB $OB; do wait_exit "$p" 20 || rc=1; done
        unset IDZ5_NET_FAULTS
        if [ $rc -eq 0 ]; then
            "$ROOT/tests/summary.sh" "$d/srv.log" > "$d/new.sum"
            if v=$(golden_match "$d/new.sum" "$ROOT/tests/golden/$c.sums"); then ok "$c: итог совпал с эталоном (вариант $v) несмотря на потери"
            else bad "$c: итог отличается от эталона"; fi
            check "$c: наблюдатель получил итоги целиком" has "$d/obs.log" "ЗАВЕРШЕНИЕ"
        else bad "$c: участники не завершились штатно"; fi
    done
}

# Клиент перезапущен с того же ip:port (новый sid) — сервер заменяет сеанс.
t_restart_addr() {
    echo "== T19. Перезапуск клиента с того же адреса (новый sid) и RST для неизвестных"
    local d="$WORK/restart"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"; sleep 0.5
    python3 "$TOOL" restart 127.0.0.1 "$PORT" > "$d/tool.out" 2>&1
    check "перезапущенный наблюдатель получил WELCOME" has "$d/tool.out" "RESTART_OK"
    check "сервер распознал перезапуск с того же адреса" has "$d/srv.log" "перезапущен с того же адреса"
    all_exit_ok $SA $SB $GA $GB && ok "бой завершён штатно" || bad "бой нарушен"
}

# Владелец роли «молчит» (SIGSTOP), ICMP не сообщит о его смерти: новичка проверяют PING-ом и заменяют.
t_silent_takeover() {
    echo "== T20. Замена молчащего владельца роли новым клиентом (проверка PING, --probe-ms)"
    local d="$WORK/takeover"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf" --probe-ms 400 --grace 20; start_all "$d"
    sleep 1; kill -STOP "$GA"
    start_client "$d" gunA2 idz5_artillery -r A; local GA2=$CP
    sleep 2
    check "сервер проверил владельца роли" has "$d/srv.log" "проверяю, жив ли владелец"
    check "молчащий владелец заменён" has "$d/srv.log" "не ответил за 400 мс"
    kill9 "$GA"
    all_exit_ok $SA $SB $GB $GA2 && ok "бой доигран, новый gun-A вышел с кодом 0" || bad "сбой"
    check "все 80 тактов отыграны" test "$(ticks_of "$d/srv.log")" = 80
}

# Запоздавший дубликат HELLO и поддельные поля заголовка.
t_ghost() {
    echo "== T21. Запоздавший дубликат HELLO не воскрешает сеанс; поддельные заголовки безвредны"
    local d="$WORK/ghost"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; sleep 0.3
    python3 "$TOOL" ghost 127.0.0.1 "$PORT" > "$d/tool.out" 2>&1
    check "сценарий выполнен" has "$d/tool.out" "GHOST_OK"
    sleep 0.3
    check "подключений ровно 2 (призрак не создан)" test "$(grep -c 'Подключён observer' "$d/srv.log")" -eq 2
    check "сервер жив" alive "$SP"
    kill -INT "$SP"; wait_exit "$SP" 10; [ $? -eq 0 ] && ok "сервер остановлен штатно" || bad "сервер не остановился"
}

# Предельные размеры: 1024 клиента, территории 1000x1000, клиент без роли при остановке сервера.
t_edge_limits() {
    echo "== T22. Пределы: таблица клиентов, поле 1000x1000, остановка сервера при ожидающих клиентах"
    local d="$WORK/limits"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; sleep 0.3
    ( ulimit -n 4096 2>/dev/null; python3 "$TOOL" overflow 127.0.0.1 "$PORT" > "$d/over.out" 2>&1 )
    check "1024 принято, остальным RST, после BYE места свободны" has "$d/over.out" "OVERFLOW_OK"
    check "сервер жив" alive "$SP"
    kill -INT "$SP"; wait_exit "$SP" 15; [ $? -eq 0 ] && ok "сервер остановлен с 1024 сеансами" || bad "сервер не остановился"
    # Поле 1000x1000: по 1000 строк карты каждой стороне.
    local g="$WORK/biggrid"; mkdir -p "$g"
    start_server "$g" "$CASES/big_grid.conf"; start_client "$g" obs idz5_observer; local OB=$CP; start_all "$g"
    if all_exit_ok $SA $SB $GA $GB $OB >/dev/null 2>&1; then ok "бой на полях 1000x1000 завершён, все вышли с кодом 0"
    else bad "бой на полях 1000x1000 нарушен"; fi
    check "6 тактов отыграны" test "$(ticks_of "$g/srv.log")" = 6
    # Клиент, ожидающий решения по занятой роли (владелец заморожен и молчит), не должен считать сервер
    # мёртвым (его таймаут 5 с, а решение ждёт 30 с) и не должен зависнуть при остановке сервера.
    local c="$WORK/claimend"; mkdir -p "$c"
    start_server "$c" "$CASES/net_long.conf" --probe-ms 30000 --reply-timeout 60000; start_all "$c"; sleep 1
    kill -STOP "$GA"
    start_client "$c" dup idz5_artillery -r A; local DP=$CP
    sleep 7
    check "ожидающий роли клиент жив спустя 7 с (сервер шлёт ему PING)" alive "$DP"
    kill -INT "$SP"; wait_exit "$DP" 8; local rc=$?
    [ $rc -eq 1 ] && ok "ожидающий клиент получил ERR при остановке сервера и вышел (код 1)" || bad "ожидающий клиент вышел с кодом $rc"
    kill9 "$GA"
}

# Фаззинг: мусор и мутации против сервера во время боя; поддельный сервер против клиентов.
t_fuzz() {
    echo "== T23. Фаззинг: сервер и клиенты переживают случайные и мутированные датаграммы"
    local d="$WORK/fuzz"; mkdir -p "$d"
    start_server "$d" "$CASES/net_long.conf"; start_all "$d"; sleep 0.3
    ( ulimit -n 4096 2>/dev/null; python3 "$ROOT/tests/fuzz_server.py" 127.0.0.1 "$PORT" 5 7 > "$d/fz.out" 2>&1 )
    check "фаззер отправил датаграммы" has "$d/fz.out" "отправлено датаграмм"
    all_exit_ok $SA $SB $GA $GB && ok "честный бой завершён штатно во время фаззинга" || bad "бой нарушен фаззингом"
    check "все 80 тактов отыграны" test "$(ticks_of "$d/srv.log")" = 80
    local prog seed crashed=0
    for prog in idz5_side idz5_artillery idz5_observer; do
        for seed in 1 2 3 4 5 6; do
            local fd="$WORK/fuzzc"; mkdir -p "$fd"; rm -f "$fd/port"
            python3 "$ROOT/tests/fuzz_client.py" "$seed" 1.5 > "$fd/port" 2>/dev/null & local FP=$!
            for _ in $(seq 1 30); do [ -s "$fd/port" ] && break; sleep 0.1; done
            local extra="-r A"; [ "$prog" = idz5_observer ] && extra=""
            timeout 20 "$BIN/$prog" -s 127.0.0.1 -p "$(head -1 "$fd/port")" $extra --quiet --server-timeout 1500 >"$fd/c.out" 2>&1; local rc=$?
            wait $FP 2>/dev/null
            [ $rc -ge 124 ] && { crashed=1; echo "      $prog seed=$seed rc=$rc"; }
            grep -q "AddressSanitizer\|runtime error" "$fd/c.out" && { crashed=1; echo "      $prog seed=$seed: sanitizer"; }
        done
    done
    [ $crashed -eq 0 ] && ok "18 запусков клиентов против поддельного сервера: ни падений, ни зависаний" || bad "клиент упал или завис"
}

t_cli_errors() {
    echo "== T14. Ошибки командной строки и конфигурации"
    local d="$WORK/cli"; mkdir -p "$d"
    "$BIN/idz5_server" --port 99999 --quiet >/dev/null 2>&1; [ $? -eq 1 ] && ok "неверный порт → код 1" || bad "неверный порт"
    "$BIN/idz5_server" --port 0 --log "$d/x.log" --quiet "$CASES/bad_cost.conf" >/dev/null 2>&1; [ $? -eq 1 ] && ok "неверная конфигурация → код 1" || bad "неверная конфигурация"
    "$BIN/idz5_server" --port 0 --log "$d/x.log" --quiet /nonexistent.conf >/dev/null 2>&1; [ $? -eq 1 ] && ok "нет файла конфигурации → код 1" || bad "нет файла"
    "$BIN/idz5_side" -s 127.0.0.1 -p 1 -r A --retries 1 --retry-ms 50 --quiet >/dev/null 2>&1; [ $? -eq 2 ] && ok "клиент без сервера → код 2" || bad "клиент без сервера"
    "$BIN/idz5_side" -s 127.0.0.1 -p 1 --quiet >/dev/null 2>&1; [ $? -eq 1 ] && ok "клиент без роли → код 1" || bad "клиент без роли"
    "$BIN/idz5_artillery" -s no.such.host.invalid -p 5000 -r A --retries 0 --quiet >/dev/null 2>&1; [ $? -eq 2 ] && ok "неразрешимое имя хоста → код 2" || bad "имя хоста"
    # порт уже занят другим сервером
    start_server "$d/a" "$CASES/t_tick0.conf"
    "$BIN/idz5_server" --port "$PORT" --log "$d/y.log" --quiet "$CASES/t_tick0.conf" >/dev/null 2>&1; [ $? -eq 1 ] && ok "занятый порт → код 1" || bad "занятый порт"
    kill -INT "$SP"; wait_exit "$SP" 5
}

ALL="lockstep_cases invariants realtime_observer observers_dynamic reconnect server_sigint server_kill9 duplicate_role garbage bad_shots absent_timeout hung_client startup_order cli_errors resume_exact many_observers transport lossy_network restart_addr silent_takeover ghost edge_limits fuzz"
RUN=${*:-$ALL}
for t in $RUN; do
    if declare -F "t_$t" >/dev/null; then "t_$t"; else echo "Неизвестный тест: $t (доступны: $ALL)"; fi
done
echo
echo "Итого: успешно $PASS, провалено $FAIL"
[ $FAIL -eq 0 ]
