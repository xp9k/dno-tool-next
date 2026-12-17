"""Задания агентов в браузере: запуски задач на агентах хостов, итог по хостам и вывод команд.

Окно только читает запуски, отменяет идущие и повторяет запуск на тех же агентах (повтор - новый запуск с
теми же шагами, подписывает ядро). Расписания окно показывает, включает и выключает и запускает вручную;
создание и правка расписаний, новые запуски и разрешение выполнять задачи - в программе.
"""

from __future__ import annotations

import time
from collections.abc import Callable
from typing import Any

from fastapi import Depends, FastAPI, HTTPException, Query
from pydantic import BaseModel, ConfigDict

from core.errors import CoreError
from core.web.auth import Session

PREFIX = "/api/tools/agent-jobs"


class RetryRequest(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True)
    only_failed: bool = True


class EnabledRequest(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True)
    enabled: bool


def install_agent_jobs_routes(app: FastAPI, runtime: Any,
                              current_session: Callable[..., Session]) -> Callable[[], None]:
    """Маршруты окна «Задания агентов»; возвращает остановку (держать нечего)."""

    def service() -> Any:
        found = getattr(runtime, "agents", None)
        if found is None:
            raise HTTPException(503, "Агенты хостов недоступны")
        return found

    def host_trails() -> dict[str, list[str]]:
        """Пути хостов по дереву: папки и имя (страница рисует их значками)."""
        store = getattr(runtime, "store", None)
        return store.host_trails() if store is not None else {}

    def jobs() -> Any:
        return service().jobs

    def call(fn: Callable[..., Any], *args: Any) -> Any:
        try:
            return fn(*args)
        except CoreError as error:
            raise HTTPException(error.status, error.message) from None

    @app.get(f"{PREFIX}/runs")
    def agent_runs(_session: Session = Depends(current_session)) -> dict:
        """Запуски, новые выше, с хостами: `hosts` - пути строкой «Папка / Имя» (поиск), `host_trails` - те же
        пути списками; `now` - время ядра (длительность идущих заданий)."""
        service = jobs()
        items = call(service.runs)
        names = call(service.host_names, [item["run_id"] for item in items], host_trails())
        for item in items:
            trails = names.get(item["run_id"], [])
            item["hosts"] = [" / ".join(trail) for trail in trails]
            item["host_trails"] = trails
        return {"items": items, "now": time.time()}

    @app.get(f"{PREFIX}/runs/{{run_id}}")
    def agent_run(run_id: str, _session: Session = Depends(current_session)) -> dict:
        """Запуск; у заданий `host_trail` - путь хоста по дереву списком, `host_path` - он же строкой
        (хост удалён - имя из задания)."""
        run = call(jobs().run, run_id)
        trails = host_trails()
        for job in run["jobs"]:
            trail = trails.get(job.get("host_iid") or "") or [job.get("host_name") or ""]
            job["host_trail"] = trail
            job["host_path"] = " / ".join(trail)
        return {**run, "now": time.time()}

    @app.get(f"{PREFIX}/jobs/{{job_id}}/output")
    def agent_job_output(job_id: str, since: int = Query(0, ge=0),
                         _session: Session = Depends(current_session)) -> dict:
        return call(jobs().output, job_id, since)

    @app.post(f"{PREFIX}/runs/{{run_id}}/cancel")
    def agent_run_cancel(run_id: str, _session: Session = Depends(current_session)) -> dict:
        return {"cancelled": call(jobs().cancel, run_id)}

    @app.post(f"{PREFIX}/runs/{{run_id}}/retry")
    def agent_run_retry(run_id: str, payload: RetryRequest, _session: Session = Depends(current_session)) -> dict:
        return call(jobs().retry, run_id, payload.only_failed)

    @app.get(f"{PREFIX}/schedules")
    def agent_schedules(_session: Session = Depends(current_session)) -> dict:
        """Расписания (как `GET /agents/schedules` ядра, у хостов ещё `trail` - путь по дереву списком и `path` -
        он же строкой) и `now` - время ядра."""
        items = call(service().schedules.items)
        trails = host_trails()
        for item in items:
            for host in item["hosts"]:
                host["trail"] = trails.get(host["iid"]) or [host["name"]]
                host["path"] = " / ".join(host["trail"])
        return {"items": items, "now": time.time()}

    @app.post(f"{PREFIX}/schedules/{{schedule_id}}/run")
    def agent_schedule_run(schedule_id: str, _session: Session = Depends(current_session)) -> dict:
        return call(service().schedules.run_now, schedule_id)

    @app.post(f"{PREFIX}/schedules/{{schedule_id}}/enabled")
    def agent_schedule_enabled(schedule_id: str, payload: EnabledRequest,
                               _session: Session = Depends(current_session)) -> dict:
        return call(service().schedules.update, schedule_id, {"enabled": payload.enabled})

    return lambda: None
