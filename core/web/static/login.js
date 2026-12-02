// Страница входа: единственный скрипт, доступный без входа.
// Пароль проверяется один раз; сессия - в cookie, недоступной скриптам страницы.
(() => {
    'use strict';
    const panel = document.getElementById('panel');
    const form = document.getElementById('form');
    const submit = document.getElementById('submit');
    const status = document.getElementById('status');
    const RELOAD_FLAG = 'dno-tool_login_reload';

    function show(message = '') {
        panel.hidden = false;
        status.textContent = message;
        document.getElementById('user').focus();
    }
    // Если после перехода снова открылся вход, браузер не сохранил cookie.
    // Повторный переход зациклился бы, поэтому сообщаем о причине.
    function enter() {
        if (sessionStorage.getItem(RELOAD_FLAG)) {
            sessionStorage.removeItem(RELOAD_FLAG);
            show('Браузер не сохранил данные входа. Разрешите cookie для этого адреса');
            return;
        }
        sessionStorage.setItem(RELOAD_FLAG, '1');
        location.replace('/');
    }
    async function restore() {
        // Старые версии хранили пароль в localStorage: он больше не нужен.
        localStorage.removeItem('dno-tool_token');
        localStorage.removeItem('dno-tool_session');
        try {
            const response = await fetch('/api/session', { credentials: 'same-origin' });
            if (response.ok) { enter(); return; }
            // Вход только что прошёл, а сессии нет: браузер отбросил cookie.
            const lost = response.status === 401 && sessionStorage.getItem(RELOAD_FLAG);
            sessionStorage.removeItem(RELOAD_FLAG);
            if (lost) { show('Браузер не сохранил данные входа. Разрешите cookie для этого адреса'); return; }
            show(response.status === 401 ? '' : `Ошибка сервера: ${response.status}`);
        } catch {
            show('Сервер недоступен');
        }
    }
    form.addEventListener('submit', async event => {
        event.preventDefault();
        submit.disabled = true;
        status.textContent = '';
        try {
            const response = await fetch('/api/login', {
                method: 'POST',
                credentials: 'same-origin',
                headers: { 'Content-Type': 'application/json', 'X-Dno-Request': '1' },
                body: JSON.stringify({ username: document.getElementById('user').value.trim(), password: document.getElementById('pass').value }),
            });
            if (response.status === 401) { status.textContent = 'Неверный логин или пароль'; return; }
            if (!response.ok) { status.textContent = `Ошибка сервера: ${response.status}`; return; }
            sessionStorage.removeItem(RELOAD_FLAG);
            enter();
        } catch {
            status.textContent = 'Сервер недоступен';
        } finally {
            submit.disabled = false;
        }
    });
    restore();
})();
