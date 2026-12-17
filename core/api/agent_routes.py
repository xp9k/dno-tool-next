"""Маршруты окна «Агенты хостов» (/agents/*). Запись - только с правами машины (core/api/policy.py)."""

from __future__ import annotations

from fastapi import FastAPI

from core.errors import Invalid, NotFound
from protocol import API_PREFIX


def register_agent_routes(app: FastAPI, runtime, auth: list) -> None:
    def agents():
        return runtime.agents

    def _check_ports(port: int, enabled: bool) -> None:
        if not enabled:
            return
        from core.web.config import load_web_config

        web = load_web_config(runtime.settings_store)
        if web.enabled and web.port == port:
            raise Invalid(f"Порт {port} занят веб-сервером управления. Выберите другой порт.")
        nodes = runtime.nodes.config()
        if nodes.listen_enabled and nodes.listen_port == port:
            raise Invalid(f"Порт {port} занят приёмом подключений нод. Выберите другой порт.")

    @app.get(f"{API_PREFIX}/agents", dependencies=auth)
    def agents_get() -> dict:
        return agents().document()

    @app.get(f"{API_PREFIX}/agents/by-host", dependencies=auth)
    def agents_by_host() -> dict:
        return {"items": agents().by_host()}

    @app.patch(f"{API_PREFIX}/agents/settings", dependencies=auth)
    def agents_settings(body: dict) -> dict:
        """Параметры агентов; смена приёма или порта перезапускает сервер (выключение - останавливает)."""
        service = agents()
        current = service.config()
        port = body.get("listen_port", current.listen_port) if isinstance(body, dict) else current.listen_port
        enabled = body.get("listen_enabled", current.listen_enabled) if isinstance(body, dict) else False
        if type(port) is int and isinstance(enabled, bool):
            _check_ports(port, enabled)
        before, after = service.update_settings(body)
        server = runtime.agent_server
        if (before.listen_enabled, before.listen_port) != (after.listen_enabled, after.listen_port) \
                or (after.listen_enabled and not server.is_running):
            server.stop()
            if after.listen_enabled:
                server.start()
        return service.document()

    @app.post(f"{API_PREFIX}/agents/server/{{action}}", dependencies=auth)
    def agents_server(action: str) -> dict:
        if action not in ("start", "stop", "restart"):
            raise NotFound("Неизвестное действие")
        server = runtime.agent_server
        if action == "stop":
            server.stop()
            ok = True
        else:
            config = agents().config()
            _check_ports(config.listen_port, True)
            ok = server.start() if action == "start" else server.restart()
        return {"ok": ok, "server": server.status()}

    @app.get(f"{API_PREFIX}/agents/enroll-key", dependencies=auth)
    def agents_enroll_key() -> dict:
        return agents().enroll_key()

    @app.post(f"{API_PREFIX}/agents/enroll-key/regenerate", dependencies=auth)
    def agents_enroll_key_regenerate() -> dict:
        return agents().regenerate_enroll_key()

    @app.get(f"{API_PREFIX}/agents/script", dependencies=auth)
    def agents_script() -> dict:
        """Готовый скрипт агента и ключ регистрации (ручная установка без пакета)."""
        from core.agents.build_script import PACKAGE_SCRIPT, agent_script, script_hash, unit_text

        return {"script": agent_script(), "script_hash": script_hash(), "unit": unit_text(PACKAGE_SCRIPT),
                **agents().enroll_key()}

    @app.get(f"{API_PREFIX}/agents/package", dependencies=auth)
    def agents_package() -> dict:
        """Пакет RPM агента из комплекта программы для ручной установки, имя и содержимое base64."""
        import base64

        from core.agents.rpm import bundled_package

        name, data = bundled_package()
        return {"file_name": name, "data": base64.b64encode(data).decode("ascii")}

    @app.post(f"{API_PREFIX}/agents/tickets", dependencies=auth)
    def agents_ticket(body: dict) -> dict:
        """Одноразовый тикет регистрации для хоста: агент из пакета, зарегистрированный им, сразу привязан."""
        from core.agents.service import TICKET_TTL_SEC

        host_iid = body.get("host_iid") if isinstance(body, dict) else None
        if not isinstance(host_iid, str) or not host_iid:
            raise Invalid("Нужен host_iid")
        service = agents()
        ticket = service.issue_ticket(host_iid)
        config = service.config()
        addresses = service.core_addresses()
        command = (f"dno-agent enroll --ticket {ticket} --core {','.join(addresses)} "
                   f"--port {config.listen_port} --fingerprint {service.fingerprint()}")
        return {"ticket": ticket, "expires_in": TICKET_TTL_SEC, "command": command, "addresses": addresses,
                "port": config.listen_port, "fingerprint": service.fingerprint()}

    @app.get(f"{API_PREFIX}/agents/runs", dependencies=auth)
    def agents_runs() -> dict:
        return {"items": agents().jobs.runs()}

    @app.post(f"{API_PREFIX}/agents/runs", dependencies=auth)
    def agents_run_start(body: dict) -> dict:
        """Запуск задачи на агентах: {task_iid, agent_ids, params?, wait_min?}; значения всех параметров задачи
        обязательны, `wait_min` - сколько задание ждёт агента (по умолчанию 15 минут)."""
        task_iid, agent_ids = body.get("task_iid"), body.get("agent_ids")
        if not isinstance(task_iid, str) or not isinstance(agent_ids, list) \
                or not all(isinstance(item, str) for item in agent_ids):
            raise Invalid("Нужны task_iid и список agent_ids")
        task = runtime.commands.find(task_iid)
        if task is None:
            raise NotFound("Задача не найдена")
        return agents().jobs.start_run(task, body.get("params"), agent_ids, wait_min=body.get("wait_min"))

    @app.get(f"{API_PREFIX}/agents/runs/{{run_id}}", dependencies=auth)
    def agents_run(run_id: str) -> dict:
        return agents().jobs.run(run_id)

    @app.patch(f"{API_PREFIX}/agents/runs/{{run_id}}/hosts", dependencies=auth)
    def agents_run_hosts(run_id: str, body: dict) -> dict:
        """Хосты запуска: {add?: [agent_id], remove?: [job_id]}."""
        unknown = set(body) - {"add", "remove"}
        if unknown:
            raise Invalid(f"Поле {sorted(unknown)[0]} не поддерживается")
        return agents().jobs.change_hosts(run_id, body.get("add"), body.get("remove"))

    @app.post(f"{API_PREFIX}/agents/runs/{{run_id}}/cancel", dependencies=auth)
    def agents_run_cancel(run_id: str) -> dict:
        return {"cancelled": agents().jobs.cancel(run_id)}

    @app.post(f"{API_PREFIX}/agents/runs/{{run_id}}/retry", dependencies=auth)
    def agents_run_retry(run_id: str, body: dict | None = None) -> dict:
        return agents().jobs.retry(run_id, (body or {}).get("only_failed", True) is not False)

    @app.delete(f"{API_PREFIX}/agents/runs/{{run_id}}", dependencies=auth)
    def agents_run_delete(run_id: str) -> dict:
        agents().jobs.delete(run_id)
        return {"ok": True}

    @app.get(f"{API_PREFIX}/agents/schedules", dependencies=auth)
    def agents_schedules() -> dict:
        import time

        return {"items": agents().schedules.items(), "now": time.time()}

    @app.post(f"{API_PREFIX}/agents/schedules", dependencies=auth)
    def agents_schedule_create(body: dict) -> dict:
        """Расписание: {task_iid, host_iids, params?, kind: once|interval|weekly, run_at | every_min | at_time и
        weekdays, wait_min?, enabled?}; значения всех параметров задачи обязательны, как у запуска."""
        return agents().schedules.create(body)

    @app.patch(f"{API_PREFIX}/agents/schedules/{{schedule_id}}", dependencies=auth)
    def agents_schedule_update(schedule_id: str, body: dict) -> dict:
        return agents().schedules.update(schedule_id, body)

    @app.delete(f"{API_PREFIX}/agents/schedules/{{schedule_id}}", dependencies=auth)
    def agents_schedule_delete(schedule_id: str) -> dict:
        agents().schedules.delete(schedule_id)
        return {"ok": True}

    @app.post(f"{API_PREFIX}/agents/schedules/{{schedule_id}}/run", dependencies=auth)
    def agents_schedule_run(schedule_id: str) -> dict:
        return agents().schedules.run_now(schedule_id)

    @app.get(f"{API_PREFIX}/agents/jobs/{{job_id}}/output", dependencies=auth)
    def agents_job_output(job_id: str, since: int = 0) -> dict:
        return agents().jobs.output(job_id, since)

    @app.post(f"{API_PREFIX}/agents/{{agent_id}}/approve", dependencies=auth)
    def agents_approve(agent_id: str, body: dict) -> dict:
        return agents().approve(agent_id, body)

    @app.patch(f"{API_PREFIX}/agents/{{agent_id}}", dependencies=auth)
    def agents_patch(agent_id: str, body: dict) -> dict:
        """Отметка привязки: агент обновляет адрес и MAC записи хоста (вкладка «Агент» свойств хоста)."""
        unknown = set(body) - {"update_host", "allow_jobs"}
        if unknown:
            raise Invalid(f"Поле {sorted(unknown)[0]} не поддерживается")
        if "update_host" in body:
            agents().set_update_host(agent_id, body["update_host"])
        if "allow_jobs" in body:
            agents().set_allow_jobs(agent_id, body["allow_jobs"])
        return {"ok": True}

    @app.post(f"{API_PREFIX}/agents/{{agent_id}}/unbind", dependencies=auth)
    def agents_unbind(agent_id: str) -> dict:
        agents().unbind(agent_id)
        return {"ok": True}

    @app.post(f"{API_PREFIX}/agents/{{agent_id}}/reject", dependencies=auth)
    def agents_reject(agent_id: str) -> dict:
        agents().reject(agent_id)
        return {"ok": True}

    @app.post(f"{API_PREFIX}/agents/{{agent_id}}/uninstall", dependencies=auth)
    def agents_uninstall(agent_id: str) -> dict:
        return agents().uninstall(agent_id)

    @app.delete(f"{API_PREFIX}/agents/{{agent_id}}", dependencies=auth)
    def agents_forget(agent_id: str) -> dict:
        agents().forget(agent_id)
        return {"ok": True}
