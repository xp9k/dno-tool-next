"""Маршруты редактора разделов (/partitions/*) и установки системы с образа (/install/*)."""

from __future__ import annotations

from fastapi import FastAPI, Request

from core.errors import Conflict, Invalid
from protocol import API_PREFIX
from protocol.recovery import RecoveryCleanRequest, RecoveryJobsCleanRequest, RecoveryRequest
from protocol.models import CLIENT_ID_HEADER


def register_partition_routes(app: FastAPI, runtime, auth: list, owner=lambda request: None) -> None:
    """owner(request) - пользователь программы: образ установки читается от его имени."""
    def client(request: Request) -> str:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip()
        if not client_id:
            raise Invalid(f"Нужен заголовок {CLIENT_ID_HEADER}")
        if not runtime.has_stream(client_id):
            raise Conflict("Сначала откройте поток событий", runtime.store.revision)
        return client_id

    @app.post(f"{API_PREFIX}/recovery", status_code=202, dependencies=auth)
    def recovery_start(request: Request, body: RecoveryRequest) -> dict:
        return runtime.partitions.start(client(request), body.model_dump(), owner(request))

    @app.post(f"{API_PREFIX}/partitions/runs", status_code=202, dependencies=auth)
    def partitions_start(request: Request, body: dict) -> dict:
        return runtime.partitions.start(client(request), body, owner(request))

    @app.post(f"{API_PREFIX}/partitions/preview", dependencies=auth)
    def partitions_preview(body: dict) -> dict:
        return runtime.partitions.preview(body)

    @app.post(f"{API_PREFIX}/partitions/efi/plan", dependencies=auth)
    def partitions_efi_plan(body: dict) -> dict:
        return runtime.partitions.efi_plan(body)

    @app.post(f"{API_PREFIX}/partitions/efi/rebuild", dependencies=auth)
    def partitions_efi_rebuild(body: dict) -> dict:
        return runtime.partitions.efi_rebuild(body)

    @app.post(f"{API_PREFIX}/install/iso", dependencies=auth)
    def install_iso(request: Request, body: dict) -> dict:
        return runtime.partitions.open_iso(body.get("path"), owner(request))

    @app.post(f"{API_PREFIX}/install/targets", dependencies=auth)
    def install_targets(body: dict) -> dict:
        return runtime.partitions.install_targets(body)

    @app.post(f"{API_PREFIX}/partitions/runs/attach", dependencies=auth)
    def partitions_attach(request: Request, body: dict) -> dict:
        return runtime.partitions.attach(client(request), body)

    @app.get(f"{API_PREFIX}/partitions/agents", dependencies=auth)
    def partitions_agents() -> dict:
        return runtime.partitions.agent_items()

    @app.get(f"{API_PREFIX}/partitions/jobs", dependencies=auth)
    def partitions_jobs(iid: str = "", active: bool = False) -> dict:
        return runtime.partitions.job_items(iid, active)

    @app.get(f"{API_PREFIX}/partitions/jobs/{{job_id}}/log", dependencies=auth)
    def partitions_job_log(job_id: str, since: int = 0) -> dict:
        return runtime.partitions.job_log(job_id, since)

    @app.post(f"{API_PREFIX}/partitions/jobs/{{job_id}}/ack", dependencies=auth)
    def partitions_job_ack(job_id: str) -> dict:
        return {"job": runtime.partitions.job_ack(job_id)}

    @app.post(f"{API_PREFIX}/partitions/jobs/clean", dependencies=auth)
    def partitions_jobs_clean(body: RecoveryJobsCleanRequest) -> dict:
        return runtime.partitions.jobs_clean(body.iid, body.ids, body.confirm)

    @app.get(f"{API_PREFIX}/partitions/recovery-logs/{{iid}}", dependencies=auth)
    def partitions_recovery_logs(iid: str, name: str = "") -> dict:
        return runtime.partitions.recovery_logs(iid, name)

    @app.get(f"{API_PREFIX}/partitions/recovery-storage/{{iid}}", dependencies=auth)
    def partitions_recovery_storage(iid: str) -> dict:
        return runtime.partitions.recovery_storage(iid)

    @app.post(f"{API_PREFIX}/partitions/recovery-storage/{{iid}}", dependencies=auth)
    def partitions_recovery_clean(iid: str, body: RecoveryCleanRequest) -> dict:
        return runtime.partitions.recovery_clean(iid, body.model_dump())

    @app.post(f"{API_PREFIX}/partitions/runs/{{run_id}}/cancel", dependencies=auth)
    def partitions_cancel(run_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return {"cancelled": runtime.partitions.cancel(run_id, client_id)}

    @app.get(f"{API_PREFIX}/partitions/runs/{{run_id}}", dependencies=auth)
    def partitions_run(run_id: str, request: Request) -> dict:
        client_id = (request.headers.get(CLIENT_ID_HEADER) or "").strip() or None
        return runtime.partitions.run_state(run_id, client_id)
