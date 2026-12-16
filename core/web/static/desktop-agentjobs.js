// Задания агентов: запуски задач на агентах хостов, итог по каждому хосту и вывод команд.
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
        cancelled: ['Отменено', 'off'], expired: ['Не взято агентом', 'warn'],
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
        ['done', 'Успешные'], ['cancelled', 'Отменённые']]);
    filter.wrap.classList.add('agent-filter-field');
    const reload = iconAction('menu_refresh', 'Обновить', () => kick());
    const toolbar = el('div', 'tool-toolbar');
    toolbar.append(search.wrap, filter.wrap, reload);
    const layout = el('div', 'agent-jobs-layout');
    const list = el('div', 'agent-runs');
    list.setAttribute('aria-label', 'Запуски');
    const detail = el('section', 'agent-detail');
    layout.append(list, detail);
    tool.content.append(toolbar, tool.status, layout);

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
    function hostsLine(names) {
        if (!names?.length) return 'нет хостов';
        const shown = names.slice(0, 3).join(', ');
        return names.length > 3 ? shown + ' и ещё ' + (names.length - 3) : shown;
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
        if (kind !== 'all' && kind !== 'active' && item.state !== kind) return false;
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
        const hosts = el('div', 'agent-run-hosts', hostsLine(item.hosts));
        hosts.title = (item.hosts || []).join(', ');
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
    search.input.addEventListener('input', renderRuns);
    filter.input.addEventListener('change', renderRuns);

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
    function renderJobs() {
        const shown = visibleJobs();
        jobs.body.replaceChildren();
        for (const job of shown) {
            const row = el('tr');
            row.tabIndex = 0;
            row.dataset.key = job.job_id;
            row.classList.toggle('selected', job.job_id === selectedJob);
            row.setAttribute('aria-selected', String(job.job_id === selectedJob));
            const host = el('td', 'agent-host', job.host_name || job.host_iid || '-');
            const state = el('td');
            state.append(chip(JOB_STATES, job.status));
            const code = el('td', 'agent-code', job.exit_code == null ? '-' : String(job.exit_code));
            if (job.exit_code != null) code.classList.add(job.exit_code === 0 ? 'ok' : 'bad');
            const time = el('td', 'agent-time', duration(job));
            time.title = job.started ? 'Начато: ' + fullDate(job.started) + (job.finished ? '\nЗавершено: ' + fullDate(job.finished) : '') : '';
            const message = el('td', 'agent-message', job.error || (job.truncated ? 'Вывод обрезан' : ''));
            message.title = job.error || '';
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
        outputTitle.textContent = 'Вывод: ' + (job.host_name || job.host_iid || '');
        copy.disabled = save.disabled = !output.text;
        const notes = [];
        if (!output.text) {
            if (output.job !== job.job_id || (!output.final && !output.status)) notes.push('Загрузка вывода…');
            else if (job.status === 'queued' || job.status === 'sent') notes.push('Агент ещё не начал выполнение: задание ждёт, пока агент выйдет на связь.');
            else if (ACTIVE.has(job.status)) notes.push('Команды пока ничего не вывели.');
            else if (job.status === 'expired') notes.push('Агент не забрал задание за отведённое время: возможно, он выключен или не на связи.');
            else notes.push('Команды ничего не вывели.');
        }
        if (output.truncated) notes.push('Вывод обрезан: ядро хранит не больше 1 МиБ на задание.');
        if (job.error) notes.push(job.error);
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
            const data = await json(BASE + '/runs', null, own.signal);
            if (current !== generation) return;
            skew = data.now * 1000 - Date.now();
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
                const live = runs.some(entry => ['queued', 'running'].includes(entry.state));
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
    // Длительность идущих заданий меняется и без новых данных.
    setInterval(() => {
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
                const state = JOB_STATES[job.status]?.[0] || job.status;
                lines.push('===== ' + (job.host_name || job.host_iid) + ': ' + state + (job.exit_code == null ? '' : ', код ' + job.exit_code)
                    + ', ' + duration(job) + (job.error ? ', ' + job.error : '') + ' =====');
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
        runs = []; cards.forEach(node => node.remove()); cards.clear();
        list.replaceChildren(); selectRun(null); lastSignature = '';
    };
    T.activate(tool);
})();
