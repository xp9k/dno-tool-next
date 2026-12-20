// Задания агентов: запуски задач на агентах хостов, итог по каждому хосту и вывод команд; над запусками -
// запланированные задачи (один раз в заданное время или периодически).
(() => {
    'use strict';
    const T = window.DNODesktopTools, D = window.DNODesktop, A = window.DNODesktopAPI;
    const { el, action, iconAction, field, select, json, makeTool, formatDuration } = T;
    const BASE = '/api/tools/agent-jobs';
    const WRAP_KEY = 'dno-agent-jobs-wrap';
    // Состояние задания: подпись и цвет.
    const JOB_STATES = {
        queued: ['В очереди', 'wait'], sent: ['Передано агенту', 'run'], running: ['Выполняется', 'run'],
        done: ['Успешно', 'ok'], failed: ['Ошибка', 'bad'], error: ['Сбой агента', 'bad'],
        cancelled: ['Отменено', 'off'], expired: ['Срок истёк', 'warn'], clock_skew: ['Проверьте часы', 'bad'],
    };
    const RUN_STATES = {
        queued: ['В очереди', 'wait'], running: ['Выполняется', 'run'], failed: ['Есть ошибки', 'bad'],
        cancelled: ['Отменён', 'off'], done: ['Успешно', 'ok'],
    };
    const ACTIVE = new Set(['queued', 'sent', 'running']);
    // Группы для полосы хода и отбора заданий запуска.
    const GROUPS = [
        ['ok', 'Успешно', ['done']],
        ['bad', 'Ошибки', ['failed', 'error', 'expired']],
        ['active', 'В работе', ['queued', 'sent', 'running']],
        ['off', 'Отменено', ['cancelled']],
    ];
    const BAR = [['ok', ['done']], ['bad', ['failed', 'error']], ['warn', ['expired']], ['run', ['running', 'sent']],
        ['wait', ['queued']], ['off', ['cancelled']]];
    const RETRYABLE = ['failed', 'error', 'expired', 'cancelled'];

    const tool = makeTool('agent-jobs', 'Задания агентов',
        'Итоги задач, которые агенты выполнили на хостах: состояние, код завершения и вывод команд.', 'АГЕНТЫ');
    const search = field('Поиск', '', 'search', { placeholder: 'Задача, хост или автор' });
    const filter = select('Показать', [['all', 'Все запуски'], ['active', 'Идут сейчас'], ['failed', 'С ошибками'],
        ['done', 'Успешные'], ['cancelled', 'Отменённые'], ['once', 'Однократные'], ['scheduled', 'По расписанию']]);
    // Вид запланированных задач: в заданное время или периодически.
    const kindFilter = select('Запланированные', [['all', 'Все'], ['once', 'В заданное время'], ['periodic', 'Периодические'],
        ['enabled', 'Включённые'], ['disabled', 'Выключенные'], ['none', 'Не показывать']]);
    kindFilter.wrap.classList.add('agent-filter-field');
    filter.wrap.classList.add('agent-filter-field');
    const reload = iconAction('menu_refresh', 'Обновить', () => kick());
    const toolbar = el('div', 'tool-toolbar');
    toolbar.append(search.wrap, filter.wrap, kindFilter.wrap, reload);
    const layout = el('div', 'agent-jobs-layout');
    // Слева сверху запланированные задачи (сворачиваются), под ними запуски.
    const side = el('div', 'agent-side');
    const planned = el('details', 'agent-planned');
    planned.open = true;
    planned.hidden = true;
    const plannedTitle = el('summary', '', 'Запланировано');
    const plannedList = el('div', 'agent-schedules');
    plannedList.setAttribute('aria-label', 'Запланированные задачи');
    planned.append(plannedTitle, plannedList);
    const list = el('div', 'agent-runs');
    list.setAttribute('aria-label', 'Запуски');
    side.append(planned, list);
    const detail = el('section', 'agent-detail');
    layout.append(side, detail);
    tool.content.append(toolbar, tool.status, layout);

    let schedules = [];
    let runs = [], selectedRun = null, run = null, selectedJob = null, jobFilter = 'all';
    let skew = 0, timer = null, controller = null, busy = false, pending = false, generation = 0;
    let lastSignature = '';
    const cards = new Map();
    const output = { job: null, seq: 0, text: '', final: false, truncated: false, status: '' };

    // --- Формат ------------------------------------------------------------------------
    const now = () => Date.now() + skew;
    function when(seconds) {
        if (!seconds) return '-';
        const date = new Date(seconds * 1000), today = new Date(now());
        const day = value => new Date(value.getFullYear(), value.getMonth(), value.getDate()).getTime();
        const days = Math.round((day(today) - day(date)) / 86400000);
        const time = date.toLocaleTimeString('ru-RU', { hour: '2-digit', minute: '2-digit' });
        if (days === 0) return 'сегодня, ' + time;
        if (days === 1) return 'вчера, ' + time;
        const options = { day: 'numeric', month: 'short' };
        if (date.getFullYear() !== today.getFullYear()) options.year = 'numeric';
        return date.toLocaleDateString('ru-RU', options) + ', ' + time;
    }
    const fullDate = seconds => (seconds ? new Date(seconds * 1000).toLocaleString('ru-RU') : '');
    function duration(job) {
        if (!job.started) return '-';
        const end = job.finished || (ACTIVE.has(job.status) ? now() / 1000 : job.started);
        return formatDuration(Math.max(0, end - job.started), { milliseconds: false });
    }
    const count = (counts, names) => names.reduce((sum, name) => sum + (counts?.[name] || 0), 0);
    // Путь хоста значками: папки сверху вниз, затем хост, между ними «›»; trail - [папка..., имя].
    function hostTrail(trail, fallback) {
        const parts = trail?.length ? trail : [fallback || '-'];
        const node = el('span', 'host-trail');
        parts.forEach((name, index) => {
            const host = index === parts.length - 1;
            if (index) node.append(el('span', 'host-trail-sep', '›'));
            const part = el('span', host ? 'host-trail-host' : 'host-trail-folder');
            part.append(D.icon(host ? 'default' : 'folder'), el('span', '', name));
            node.append(part);
        });
        return node;
    }
    // Строка хостов карточки: первые три пути значками, остальные числом.
    function hostsLine(trails) {
        const node = el('div', 'agent-run-hosts');
        if (!trails?.length) { node.textContent = 'нет хостов'; return node; }
        trails.slice(0, 3).forEach((trail, index) => {
            if (index) node.append(', ');
            node.append(hostTrail(trail));
        });
        if (trails.length > 3) node.append(' и ещё ' + (trails.length - 3));
        node.title = trails.map(trail => trail.join(' / ')).join('\n');
        return node;
    }
    function summary(item) {
        const c = item.counts || {}, parts = ['успешно ' + count(c, ['done']) + ' из ' + item.total];
        const bad = count(c, ['failed', 'error']), expired = count(c, ['expired']);
        const active = count(c, ['queued', 'sent', 'running']), off = count(c, ['cancelled']);
        if (bad) parts.push('ошибок: ' + bad);
        if (expired) parts.push('не взято: ' + expired);
        if (active) parts.push('в работе: ' + active);
        if (off) parts.push('отменено: ' + off);
        return parts.join(' · ');
    }
    function chip(states, state) {
        const [label, tone] = states[state] || [state, 'wait'];
        const node = el('span', 'agent-chip ' + tone, label);
        if (tone === 'run') node.classList.add('live');
        return node;
    }
    function bar(counts, total) {
        const node = el('div', 'agent-bar');
        node.setAttribute('aria-hidden', 'true');
        for (const [tone, names] of BAR) {
            const value = count(counts, names);
            if (!value) continue;
            const part = el('span', tone);
            part.style.flexGrow = String(value);
            node.append(part);
        }
        if (!total) node.append(el('span', 'off'));
        return node;
    }
    // Управляющие последовательности терминала в выводе только мешают читать.
    const clean = text => text.replace(/\x1b\[[0-9;?]*[ -\/]*[@-~]/g, '').replace(/\x1b\][^\x07\x1b]*(\x07|\x1b\\)/g, '').replace(/\r(?!\n)/g, '\n');

    // --- Список запусков ---------------------------------------------------------------
    function matches(item) {
        const kind = filter.input.value;
        if (kind === 'active' && !['queued', 'running'].includes(item.state)) return false;
        if (kind === 'scheduled' && !item.schedule_id) return false;
        if (kind === 'once' && (item.schedule_id || String(item.author || '').startsWith('по расписанию'))) return false;
        if (!['all', 'active', 'scheduled', 'once'].includes(kind) && item.state !== kind) return false;
        const query = search.input.value.trim().toLocaleLowerCase('ru-RU');
        if (!query) return true;
        return [item.task_name, item.author, ...(item.hosts || [])].some(text => String(text || '').toLocaleLowerCase('ru-RU').includes(query));
    }
    function card(item) {
        let node = cards.get(item.run_id);
        if (!node) {
            node = D.button('', () => selectRun(item.run_id), 'agent-run');
            node.addEventListener('keydown', event => {
                if (event.key !== 'ArrowDown' && event.key !== 'ArrowUp') return;
                event.preventDefault();
                const visible = [...list.querySelectorAll('.agent-run:not([hidden])')];
                visible[visible.indexOf(node) + (event.key === 'ArrowDown' ? 1 : -1)]?.focus();
            });
            cards.set(item.run_id, node);
        }
        const top = el('div', 'agent-run-top');
        top.append(el('span', 'agent-run-name', item.task_name || 'Без названия'), chip(RUN_STATES, item.state));
        const meta = el('div', 'agent-run-meta', when(item.created) + (item.author ? ' · ' + item.author : ''));
        meta.title = fullDate(item.created);
        const hosts = hostsLine(item.host_trails || (item.hosts || []).map(name => [name]));
        node.replaceChildren(top, meta, hosts, bar(item.counts, item.total), el('div', 'agent-run-summary', summary(item)));
        node.setAttribute('aria-current', String(item.run_id === selectedRun));
        node.setAttribute('aria-label', (item.task_name || 'Без названия') + ', ' + (RUN_STATES[item.state]?.[0] || item.state) + ', ' + when(item.created));
        return node;
    }
    function renderRuns() {
        const alive = new Set(runs.map(item => item.run_id));
        for (const [id, node] of cards) if (!alive.has(id)) { node.remove(); cards.delete(id); }
        let shown = 0, previous = null;
        for (const item of runs) {
            const node = card(item);
            node.hidden = !matches(item);
            if (!node.hidden) shown++;
            // Порядок меняется только при новых запусках: узлы переставляются, фокус остаётся.
            const expected = previous ? previous.nextSibling : list.firstChild;
            if (expected !== node) list.insertBefore(node, expected);
            previous = node;
        }
        list.querySelector('.agent-empty')?.remove();
        if (!shown) {
            const text = runs.length ? 'Нет запусков, подходящих под отбор.'
                : 'Запусков пока нет. Задачу агентам даёт программа DNO Tool: «Настройки» > «Данные» > «Агенты хостов», вкладка «Задачи».';
            list.append(el('p', 'agent-empty', text));
        }
    }
    search.input.addEventListener('input', () => { renderSchedules(); renderRuns(); });
    filter.input.addEventListener('change', renderRuns);
    kindFilter.input.addEventListener('change', () => renderSchedules());

    // --- Расписания --------------------------------------------------------------------
    const DAY_NAMES = ['Пн', 'Вт', 'Ср', 'Чт', 'Пт', 'Сб', 'Вс'];
    function everyText(minutes) {
        if (minutes > 0 && minutes % 1440 === 0) return minutes === 1440 ? 'Раз в сутки' : 'Каждые ' + minutes / 1440 + ' сут';
        if (minutes > 0 && minutes % 60 === 0) return minutes === 60 ? 'Каждый час' : 'Каждые ' + minutes / 60 + ' ч';
        return 'Каждые ' + minutes + ' мин';
    }
    function daysText(days) {
        const list = [...new Set(days || [])].filter(day => day >= 1 && day <= 7).sort((a, b) => a - b);
        const key = list.join(',');
        if (list.length === 7) return 'Каждый день';
        if (key === '1,2,3,4,5') return 'По будням';
        if (key === '6,7') return 'По выходным';
        return list.map(day => DAY_NAMES[day - 1]).join(', ');
    }
    function ruleText(item) {
        if (item.kind === 'once') return 'В заданное время: ' + when(item.run_at);
        return item.kind === 'interval' ? everyText(item.every_min) : daysText(item.weekdays) + ' в ' + item.at_time;
    }
    // «через 2 ч 05 мин» до срока по времени ядра.
    function untilText(seconds) {
        const left = Math.round(seconds - now() / 1000);
        if (left <= 0) return 'сейчас';
        const minutes = Math.ceil(left / 60);
        if (minutes < 60) return 'через ' + minutes + ' мин';
        const hours = Math.floor(minutes / 60), rest = minutes % 60;
        if (hours < 48) return 'через ' + hours + ' ч' + (rest ? ' ' + String(rest).padStart(2, '0') + ' мин' : '');
        return 'через ' + Math.round(hours / 24) + ' дн';
    }
    function scheduleMatches(item) {
        const kind = kindFilter.input.value;
        if (kind === 'once' && item.kind !== 'once') return false;
        if (kind === 'periodic' && item.kind === 'once') return false;
        if (kind === 'enabled' && !item.enabled) return false;
        if (kind === 'disabled' && item.enabled) return false;
        const query = search.input.value.trim().toLocaleLowerCase('ru-RU');
        if (!query) return true;
        return [item.task_name, ruleText(item), ...(item.hosts || []).map(host => host.path || host.name)]
            .some(text => String(text || '').toLocaleLowerCase('ru-RU').includes(query));
    }
    function scheduleCard(item) {
        const node = el('article', 'agent-schedule' + (item.enabled ? '' : ' disabled'));
        const top = el('div', 'agent-run-top');
        const state = item.last_error ? ['Ошибка', 'bad'] : item.enabled ? ['Ждёт', 'wait'] : ['Выключено', 'off'];
        top.append(el('span', 'agent-run-name', item.task_name || 'Задача не найдена'), el('span', 'agent-chip ' + state[1], state[0]));
        const rule = el('div', 'agent-schedule-rule', ruleText(item));
        rule.title = item.wait_min ? 'Время на получение: ' + item.wait_min + ' мин' : 'Без ограничения времени получения';
        const next = el('div', 'agent-schedule-next');
        if (item.enabled && item.next_run) {
            next.append(el('span', '', 'Следующий: ' + when(item.next_run)), el('strong', 'agent-schedule-until', untilText(item.next_run)));
            next.dataset.at = String(item.next_run);
            next.title = fullDate(item.next_run);
        } else {
            next.append(el('span', '', 'Не запускается: выключено'));
        }
        const hosts = hostsLine((item.hosts || []).map(host => host.trail || [host.name]));
        node.append(top, rule, next, hosts);
        if (item.last_error) {
            node.append(el('div', 'agent-schedule-error', item.last_error));
        } else if (item.last_run) {
            const last = el('div', 'agent-schedule-last');
            last.append(el('span', '', 'Последний: ' + when(item.last_run)));
            if (item.last_state) last.append(chip(RUN_STATES, item.last_state));
            last.title = fullDate(item.last_run);
            node.append(last);
        }
        if (item.last_skipped) node.append(el('div', 'agent-schedule-skipped', 'Пропущены: ' + item.last_skipped));
        const buttons = el('div', 'agent-schedule-actions');
        const runNow = action('Выполнить сейчас', () => runSchedule(item, runNow), true);
        runNow.disabled = !item.task_name;
        const toggle = action(item.enabled ? 'Выключить' : 'Включить', () => toggleSchedule(item, toggle));
        buttons.append(runNow, toggle);
        if (item.last_run_id) buttons.append(action('Последний запуск', () => showScheduleRun(item)));
        for (const button of buttons.children) button.dataset.key = item.schedule_id + ':' + button.textContent;
        node.append(buttons);
        return node;
    }
    function renderSchedules() {
        planned.hidden = !schedules.length || kindFilter.input.value === 'none';
        const shown = schedules.filter(scheduleMatches);
        plannedTitle.textContent = 'Запланировано: ' + schedules.length;
        keepFocus(plannedList, () => {
            plannedList.replaceChildren(...shown.map(scheduleCard));
            if (schedules.length && !shown.length) plannedList.append(el('p', 'agent-empty', 'Нет запланированных задач, подходящих под поиск.'));
        });
    }
    function showScheduleRun(item) {
        if (!item.last_run_id) return;
        filter.input.value = 'all';
        renderRuns();
        selectRun(item.last_run_id);
    }
    async function runSchedule(item, button) {
        const count = (item.hosts || []).length;
        if (!window.confirm('Выполнить задачу «' + (item.task_name || '') + '» на хостах расписания (' + count + ') сейчас?\nСроки расписания не изменятся.')) return;
        button.disabled = true;
        try {
            const result = await json(BASE + '/schedules/' + encodeURIComponent(item.schedule_id) + '/run', {});
            const skipped = (result.skipped || []).map(entry => entry.host_name + ': ' + entry.reason);
            tool.message('Запущено на хостах: ' + result.started + (skipped.length ? '. Пропущены: ' + skipped.join('; ') : ''), skipped.length > 0);
            filter.input.value = 'all';
            renderRuns();
            selectRun(result.run_id);
            kick();
        } catch (error) { tool.message(error.message, true); button.disabled = false; }
    }
    async function toggleSchedule(item, button) {
        button.disabled = true;
        try {
            await json(BASE + '/schedules/' + encodeURIComponent(item.schedule_id) + '/enabled', { enabled: !item.enabled });
            tool.message(item.enabled ? 'Расписание выключено' : 'Расписание включено');
            kick();
        } catch (error) { tool.message(error.message, true); button.disabled = false; }
    }

    // --- Запуск ------------------------------------------------------------------------
    const placeholder = el('div', 'agent-empty agent-placeholder');
    placeholder.append(D.icon('agent_jobs'), el('p', '', 'Выберите запуск, чтобы увидеть итог на каждом хосте и вывод команд.'));
    const head = el('div', 'agent-detail-head');
    const back = action('‹ Запуски', () => selectRun(null));
    back.classList.add('agent-back');
    const titleBox = el('div', 'agent-detail-title');
    const title = el('h3');
    const meta = el('p');
    titleBox.append(title, meta);
    const actions = el('div', 'agent-actions');
    const cancelButton = action('Отменить', cancelRun);
    const retryFailed = action('Повторить неудачные', () => retry(true), true);
    const retryAll = action('Повторить на всех', () => retry(false));
    const report = action('Сохранить отчёт', saveReport);
    report.prepend(D.icon('menu_save'));
    actions.append(cancelButton, retryFailed, retryAll, report);
    head.append(back, titleBox, actions);
    const filters = el('div', 'agent-filters');
    filters.setAttribute('role', 'group');
    filters.setAttribute('aria-label', 'Отбор хостов');
    const steps = el('details', 'tool-card agent-steps');
    const stepsTitle = el('summary');
    const stepsList = el('ol');
    steps.append(stepsTitle, stepsList);
    const jobs = T.table(['Хост', 'Состояние', 'Код', 'Длительность', 'Сообщение']);
    jobs.wrap.classList.add('agent-jobs-table');
    const outputBox = el('div', 'agent-output');
    const outputHead = el('div', 'agent-output-head');
    const outputTitle = el('span', 'agent-output-title');
    const wrapLabel = el('label', 'agent-wrap');
    const wrapInput = el('input');
    wrapInput.type = 'checkbox';
    try { wrapInput.checked = localStorage.getItem(WRAP_KEY) !== '0'; } catch { wrapInput.checked = true; }
    wrapLabel.append(wrapInput, el('span', '', 'Перенос строк'));
    const copy = action('Копировать', copyOutput);
    const save = action('Сохранить', () => {
        const job = currentJob();
        if (job) T.download(fileName((job.host_name || 'host') + '_' + (run?.task_name || 'output')) + '.txt', output.text, 'text/plain;charset=utf-8');
    });
    outputHead.append(outputTitle, wrapLabel, copy, save);
    const outputText = el('pre');
    outputText.tabIndex = 0;
    outputText.setAttribute('aria-label', 'Вывод команд');
    const outputNote = el('div', 'agent-output-note');
    outputBox.append(outputHead, outputText, outputNote);
    function applyWrap() { outputBox.classList.toggle('wrap', wrapInput.checked); }
    wrapInput.addEventListener('change', () => { applyWrap(); try { localStorage.setItem(WRAP_KEY, wrapInput.checked ? '1' : '0'); } catch {} });
    applyWrap();
    detail.append(placeholder);

    const fileName = text => String(text).replace(/[\\/:*?"<>|\s]+/g, '_').slice(0, 120);
    const currentJob = () => run?.jobs.find(job => job.job_id === selectedJob) || null;
    function visibleJobs() {
        const names = jobFilter === 'all' ? null : GROUPS.find(([key]) => key === jobFilter)?.[2];
        return (run?.jobs || []).filter(job => !names || names.includes(job.status));
    }
    // Живое обновление пересобирает строки: фокус клавиатуры возвращается на ту же строку или кнопку.
    function keepFocus(container, render) {
        const key = container.contains(document.activeElement) ? document.activeElement.dataset.key : null;
        render();
        if (key) container.querySelector('[data-key="' + CSS.escape(key) + '"]')?.focus({ preventScroll: true });
    }

    function selectRun(runId) {
        if (runId === selectedRun) {
            layout.classList.toggle('show-detail', !!runId);
            tool.content.classList.toggle('agent-detail-open', !!runId);
            return;
        }
        selectedRun = runId; run = null; selectedJob = null; jobFilter = 'all'; lastSignature = '';
        resetOutput(null);
        cards.forEach((node, id) => node.setAttribute('aria-current', String(id === runId)));
        layout.classList.toggle('show-detail', !!runId);
        tool.content.classList.toggle('agent-detail-open', !!runId);
        detail.replaceChildren(runId ? loading() : placeholder);
        if (runId) kick();
    }
    function loading() { return el('p', 'agent-empty', 'Загрузка…'); }

    function renderRun() {
        if (!run) return;
        if (!head.isConnected) detail.replaceChildren(head, filters, steps, jobs.wrap, outputBox);
        const active = ACTIVE.has(run.state) || run.state === 'queued' || run.state === 'running';
        title.replaceChildren(el('span', '', run.task_name || 'Без названия'), chip(RUN_STATES, run.state));
        const parts = ['Запущен ' + when(run.created)];
        if (run.author) parts.push('автор: ' + run.author);
        parts.push('хостов: ' + run.total, 'предел времени: ' + formatDuration(run.timeout, { milliseconds: false }));
        meta.textContent = parts.join(' · ');
        meta.title = fullDate(run.created);
        cancelButton.hidden = !active;
        retryFailed.hidden = active || !count(run.counts, RETRYABLE);
        retryAll.hidden = active;
        // Отбор хостов: только группы, в которых есть задания.
        const groups = [['all', 'Все', run.total], ...GROUPS.map(([key, label, names]) => [key, label, count(run.counts, names)]).filter(entry => entry[2])];
        if (!groups.some(([key]) => key === jobFilter)) jobFilter = 'all';
        keepFocus(filters, () => {
            filters.replaceChildren();
            for (const [key, label, value] of groups) {
                const button = D.button('', () => chooseGroup(key), 'agent-filter ' + key);
                button.dataset.key = key;
                button.append(el('span', '', label), el('strong', '', String(value)));
                button.setAttribute('aria-pressed', String(jobFilter === key));
                filters.append(button);
            }
        });
        stepsTitle.textContent = 'Команды задачи (' + run.steps.length + ')';
        stepsList.replaceChildren(...run.steps.map(text => { const item = el('li'); item.append(el('pre', '', text)); return item; }));
        keepFocus(jobs.body, renderJobs);
        renderOutput();
    }
    // Отбор хостов: если выбранный хост не в группе, показывается вывод первого хоста группы.
    function chooseGroup(key) {
        jobFilter = key;
        const shown = visibleJobs();
        if (shown.length && !shown.some(job => job.job_id === selectedJob)) selectJob(shown[0].job_id, true);
        renderRun();
    }
    function jobNotice(job) {
        if (job.deadline_issue === 'clock_skew') {
            const detail = job.expires
                ? 'Агент отклонил задание ' + fullDate(job.finished) + ', хотя срок получения истекал только ' + fullDate(job.expires) + '.'
                : 'Агент отклонил задание при получении.';
            return detail + ' Сверьте часы хоста и ядра, затем повторите запуск.';
        }
        if (job.deadline_issue === 'expired')
            return 'Агент не успел принять задание до ' + fullDate(job.expires) + '. Проверьте связь с хостом и повторите запуск.';
        if (job.status === 'queued' || job.status === 'sent')
            return job.expires ? 'Принять до ' + fullDate(job.expires) : 'Без ограничения времени получения';
        return job.error || '';
    }
    function renderJobs() {
        const shown = visibleJobs();
        jobs.body.replaceChildren();
        for (const job of shown) {
            const row = el('tr');
            row.tabIndex = 0;
            row.dataset.key = job.job_id;
            row.classList.toggle('selected', job.job_id === selectedJob);
            row.setAttribute('aria-selected', String(job.job_id === selectedJob));
            const host = el('td', 'agent-host');
            host.append(hostTrail(job.host_trail, job.host_name || job.host_iid));
            host.title = job.host_path || job.host_name || '';
            const state = el('td');
            state.append(chip(JOB_STATES, job.deadline_issue || job.status));
            const code = el('td', 'agent-code', job.exit_code == null ? '-' : String(job.exit_code));
            if (job.exit_code != null) code.classList.add(job.exit_code === 0 ? 'ok' : 'bad');
            const time = el('td', 'agent-time', duration(job));
            time.title = job.started ? 'Начато: ' + fullDate(job.started) + (job.finished ? '\nЗавершено: ' + fullDate(job.finished) : '') : '';
            const message = el('td', 'agent-message', jobNotice(job) || (job.truncated ? 'Вывод обрезан' : ''));
            message.title = message.textContent;
            row.append(host, state, code, time, message);
            row.addEventListener('click', () => selectJob(job.job_id, true));
            row.addEventListener('keydown', event => {
                if (event.key === 'Enter' || event.key === ' ') { event.preventDefault(); selectJob(job.job_id, true); }
                else if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
                    event.preventDefault();
                    (event.key === 'ArrowDown' ? row.nextElementSibling : row.previousElementSibling)?.focus();
                }
            });
            jobs.body.append(row);
        }
        if (!shown.length) {
            const row = el('tr'), cell = el('td', 'agent-none', 'Нет хостов в этой группе');
            cell.colSpan = 5;
            row.append(cell);
            jobs.body.append(row);
        }
    }
    function selectJob(jobId, load) {
        if (jobId === selectedJob) return;
        selectedJob = jobId;
        resetOutput(jobId);
        if (!load) return;
        jobs.body.querySelectorAll('tr[data-key]').forEach(row => {
            row.classList.toggle('selected', row.dataset.key === jobId);
            row.setAttribute('aria-selected', String(row.dataset.key === jobId));
        });
        renderOutput();
        kick();
    }
    function resetOutput(jobId) {
        Object.assign(output, { job: jobId, seq: 0, text: '', final: false, truncated: false, status: '' });
        outputText.replaceChildren();
    }
    function renderOutput() {
        const job = currentJob();
        outputBox.hidden = !job;
        if (!job) return;
        outputTitle.replaceChildren('Вывод: ', hostTrail(job.host_trail, job.host_name || job.host_iid));
        outputTitle.title = 'Вывод: ' + (job.host_path || job.host_name || '');
        copy.disabled = save.disabled = !output.text;
        const notes = [];
        if (!output.text && !job.deadline_issue) {
            if (output.job !== job.job_id || (!output.final && !output.status)) notes.push('Загрузка вывода…');
            else if (job.status === 'queued' || job.status === 'sent') notes.push('Агент ещё не начал выполнение: задание ждёт, пока агент выйдет на связь.');
            else if (ACTIVE.has(job.status)) notes.push('Команды пока ничего не вывели.');
            else if (job.status === 'expired') notes.push('Агент не забрал задание за отведённое время: возможно, он выключен или не на связи.');
            else notes.push('Команды ничего не вывели.');
        }
        if (output.truncated) notes.push('Вывод обрезан: ядро хранит не больше 1 МиБ на задание.');
        const notice = jobNotice(job);
        if (notice) notes.push(notice);
        outputNote.textContent = notes.join(' ');
        outputNote.hidden = !notes.length;
        outputText.hidden = !output.text;
    }

    // --- Опрос ------------------------------------------------------------------------
    function kick() {
        clearTimeout(timer);
        if (busy) { pending = true; return; }
        refresh();
    }
    function signature(item) { return item ? item.state + JSON.stringify(item.counts) + item.total : ''; }
    async function refresh() {
        if (busy || !D.visible(tool.id) || !A.authenticated()) return;
        clearTimeout(timer);
        busy = true;
        const own = new AbortController(), current = generation;
        controller = own;
        try {
            const [data, plan] = await Promise.all([json(BASE + '/runs', null, own.signal), json(BASE + '/schedules', null, own.signal)]);
            if (current !== generation) return;
            skew = data.now * 1000 - Date.now();
            schedules = plan.items;
            renderSchedules();
            runs = data.items;
            renderRuns();
            const item = runs.find(entry => entry.run_id === selectedRun);
            if (selectedRun && !item) {
                selectRun(null);
            } else if (item && (!run || signature(item) !== lastSignature || ['queued', 'running'].includes(item.state))) {
                const loaded = await json(BASE + '/runs/' + encodeURIComponent(item.run_id), null, own.signal);
                if (current !== generation || loaded.run_id !== selectedRun) return;
                skew = loaded.now * 1000 - Date.now();
                run = loaded;
                lastSignature = signature(item);
                if (!currentJob()) {
                    // Сначала показывается вывод хоста с ошибкой: его обычно и ищут.
                    const first = run.jobs.find(job => ['failed', 'error'].includes(job.status)) || run.jobs[0];
                    selectedJob = null;
                    if (first) selectJob(first.job_id, false);
                }
                renderRun();
            }
            await loadOutput(own.signal, current);
            tool.message('');
        } catch (error) {
            if (error.name !== 'AbortError') tool.message(error.message, true);
        } finally {
            // Остановленный опрос (окно скрыто, выход) не планирует следующий шаг: его начнёт новый.
            if (current !== generation) return;
            busy = false;
            if (controller === own) controller = null;
            if (D.visible(tool.id) && A.authenticated()) {
                // Скорый запуск по расписанию тоже опрашивается чаще: он появится в списке сам.
                const soon = schedules.some(entry => entry.enabled && entry.next_run && entry.next_run - now() / 1000 < 60);
                const live = soon || runs.some(entry => ['queued', 'running'].includes(entry.state));
                timer = setTimeout(refresh, pending ? 0 : live ? 2000 : 10000);
            }
            pending = false;
        }
    }
    async function loadOutput(signal, current) {
        const job = currentJob();
        if (!job || output.job !== job.job_id) return;
        // Итоговый вывод дочитывается один раз после завершения задания.
        if (output.final && !ACTIVE.has(job.status)) return;
        if (job.status === 'queued' && output.status) { renderOutput(); return; }
        const data = await json(BASE + '/jobs/' + encodeURIComponent(job.job_id) + '/output?since=' + output.seq, null, signal);
        if (current !== generation || output.job !== job.job_id) return;
        if (data.text) {
            const follow = outputText.scrollHeight - outputText.scrollTop - outputText.clientHeight < 24;
            const chunk = clean(data.text);
            output.text += chunk;
            outputText.append(document.createTextNode(chunk));
            outputText.hidden = false;
            if (follow) outputText.scrollTop = outputText.scrollHeight;
        }
        Object.assign(output, { seq: data.seq, truncated: data.truncated, status: data.status, final: !ACTIVE.has(data.status) });
        renderOutput();
    }
    // Длительность идущих заданий и время до запуска по расписанию меняются и без новых данных.
    setInterval(() => {
        if (D.visible(tool.id)) {
            plannedList.querySelectorAll('.agent-schedule-next[data-at]').forEach(node => {
                node.querySelector('.agent-schedule-until').textContent = untilText(Number(node.dataset.at));
            });
        }
        if (run && D.visible(tool.id) && run.jobs.some(job => ACTIVE.has(job.status) && job.started)) {
            const byId = new Map(run.jobs.map(job => [job.job_id, job]));
            jobs.body.querySelectorAll('tr[data-key]').forEach(row => {
                const job = byId.get(row.dataset.key);
                if (job && ACTIVE.has(job.status)) row.querySelector('.agent-time').textContent = duration(job);
            });
        }
    }, 1000);

    // --- Действия ---------------------------------------------------------------------
    async function cancelRun() {
        if (!run || !window.confirm('Отменить запуск «' + run.task_name + '»?\nЗадания в очереди не начнутся, выполняющиеся агенты прервут.')) return;
        cancelButton.disabled = true;
        try {
            const result = await json(BASE + '/runs/' + encodeURIComponent(run.run_id) + '/cancel', {});
            tool.message(result.cancelled ? 'Отменено заданий: ' + result.cancelled : 'Отменять уже нечего: задания завершились');
            lastSignature = '';
            kick();
        } catch (error) { tool.message(error.message, true); }
        finally { cancelButton.disabled = false; }
    }
    async function retry(onlyFailed) {
        if (!run) return;
        const hosts = onlyFailed ? count(run.counts, RETRYABLE) : run.total;
        const question = onlyFailed ? 'Повторить задачу «' + run.task_name + '» на хостах без успеха (' + hosts + ')?'
            : 'Повторить задачу «' + run.task_name + '» на всех хостах запуска (' + hosts + ')?';
        if (!window.confirm(question + '\nАгенты выполнят те же команды ещё раз.')) return;
        retryFailed.disabled = retryAll.disabled = true;
        try {
            const result = await json(BASE + '/runs/' + encodeURIComponent(run.run_id) + '/retry', { only_failed: onlyFailed });
            const skipped = (result.skipped || []).map(item => item.host_name + ': ' + item.reason);
            tool.message('Новый запуск на хостах: ' + result.started + (skipped.length ? '. Пропущены: ' + skipped.join('; ') : ''), skipped.length > 0);
            filter.input.value = 'all';
            selectRun(result.run_id);
        } catch (error) { tool.message(error.message, true); }
        finally { retryFailed.disabled = retryAll.disabled = false; }
    }
    async function copyOutput() {
        try {
            await navigator.clipboard.writeText(output.text);
            tool.message('Вывод скопирован');
        } catch {
            // Буфер обмена без HTTPS недоступен: выделить текст, чтобы скопировать вручную.
            const range = document.createRange();
            range.selectNodeContents(outputText);
            const selection = window.getSelection();
            selection.removeAllRanges();
            selection.addRange(range);
            tool.message('Текст выделен: нажмите Ctrl+C');
        }
    }
    async function saveReport() {
        if (!run) return;
        const snapshot = run;
        report.disabled = true;
        try {
            const lines = ['Задача: ' + snapshot.task_name, 'Запущен: ' + fullDate(snapshot.created) + (snapshot.author ? ', автор: ' + snapshot.author : ''),
                'Итог: ' + summary(snapshot), ''];
            snapshot.steps.forEach((text, index) => lines.push('Команда ' + (index + 1) + ':', text, ''));
            for (const [index, job] of snapshot.jobs.entries()) {
                tool.message('Сбор отчёта: ' + (index + 1) + ' из ' + snapshot.jobs.length);
                const data = await json(BASE + '/jobs/' + encodeURIComponent(job.job_id) + '/output?since=0');
                const state = JOB_STATES[job.deadline_issue || job.status]?.[0] || job.status;
                const notice = jobNotice(job);
                lines.push('===== ' + (job.host_path || job.host_name || job.host_iid) + ': ' + state + (job.exit_code == null ? '' : ', код ' + job.exit_code)
                    + ', ' + duration(job) + (notice ? ', ' + notice : '') + ' =====');
                lines.push(clean(data.text || '').replace(/\n$/, '') || '(нет вывода)');
                if (data.truncated) lines.push('(вывод обрезан)');
                lines.push('');
            }
            const stamp = new Date(snapshot.created * 1000).toISOString().slice(0, 16).replace(/[-:T]/g, '');
            T.download(fileName(snapshot.task_name || 'agents') + '_' + stamp + '.txt', lines.join('\n'), 'text/plain;charset=utf-8');
            tool.message('Отчёт сохранён');
        } catch (error) { if (error.name !== 'AbortError') tool.message(error.message, true); }
        finally { report.disabled = false; }
    }

    tool.refresh = kick;
    tool.stop = () => { ++generation; clearTimeout(timer); controller?.abort(); busy = false; pending = false; };
    tool.clear = () => {
        runs = []; schedules = []; plannedList.replaceChildren(); planned.hidden = true; cards.forEach(node => node.remove()); cards.clear();
        list.replaceChildren(); selectRun(null); lastSignature = '';
    };
    T.activate(tool);
})();
