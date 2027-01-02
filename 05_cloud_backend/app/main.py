from __future__ import annotations

import asyncio
from contextlib import asynccontextmanager
import hmac
import json
import logging
from typing import Any, Callable, Optional

from fastapi import FastAPI, Header, HTTPException, Query, Request
from fastapi.middleware.gzip import GZipMiddleware
from fastapi.responses import JSONResponse

from .config import Settings
from .db import Database
from .service import (
    BatchValidationError,
    ingest_batch,
    query_latest,
    query_series,
    query_since,
    query_summary,
)

logger = logging.getLogger("pocket_seasons.api")


def _extract_bearer(authorization: Optional[str]) -> str:
    if not authorization:
        raise HTTPException(status_code=401, detail="missing_authorization")
    parts = authorization.split(" ", 1)
    if len(parts) != 2 or parts[0].lower() != "bearer" or not parts[1].strip():
        raise HTTPException(status_code=401, detail="invalid_authorization_scheme")
    return parts[1].strip()


def _verify_ingest_token(token: str, settings: Settings) -> str:
    for expected_token, bound_device_id in settings.ingest_tokens.items():
        if hmac.compare_digest(token, expected_token):
            return bound_device_id
    raise HTTPException(status_code=401, detail="invalid_ingest_token")


def _verify_read_token(token: str, settings: Settings) -> None:
    for expected_token in settings.read_tokens:
        if hmac.compare_digest(token, expected_token):
            return
    raise HTTPException(status_code=401, detail="invalid_read_token")


def create_app(
    settings: Optional[Settings] = None,
    clock_fn: Optional[Callable[[], int]] = None,
) -> FastAPI:
    cfg = settings or Settings.from_env()
    db = Database(
        db_path=cfg.db_path,
        synchronous=cfg.sqlite_synchronous,
        busy_timeout_ms=cfg.read_busy_timeout_ms,
    )
    read_sem = asyncio.Semaphore(cfg.read_concurrency_limit)

    @asynccontextmanager
    async def lifespan(_app: FastAPI):
        try:
            yield
        finally:
            db.close()

    app = FastAPI(
        title="Pocket Seasons Cloud Backend",
        version="1.3.0",
        docs_url=None,
        redoc_url=None,
        openapi_url=None,
        lifespan=lifespan,
    )
    app.state.settings = cfg
    app.state.db = db

    app.add_middleware(GZipMiddleware, minimum_size=500)

    @app.middleware("http")
    async def enforce_body_limit(request: Request, call_next):
        content_length = request.headers.get("content-length")
        if content_length is not None:
            try:
                if int(content_length) > cfg.max_body_bytes:
                    return JSONResponse(
                        status_code=413,
                        content={"ok": False, "detail": "payload_too_large"},
                    )
            except ValueError:
                return JSONResponse(
                    status_code=400,
                    content={"ok": False, "detail": "invalid_content_length"},
                )
        return await call_next(request)

    def _now() -> Optional[int]:
        return clock_fn() if clock_fn is not None else None

    async def _run_bounded_read(fn: Callable[[], Any]) -> Any:
        try:
            await asyncio.wait_for(read_sem.acquire(), timeout=cfg.read_timeout_sec)
        except asyncio.TimeoutError as exc:
            raise HTTPException(status_code=503, detail="read_queue_timeout") from exc
        try:
            return await asyncio.wait_for(
                asyncio.to_thread(fn),
                timeout=cfg.read_timeout_sec,
            )
        except asyncio.TimeoutError as exc:
            raise HTTPException(status_code=504, detail="read_execution_timeout") from exc
        finally:
            read_sem.release()

    @app.get("/healthz")
    async def healthz():
        return {
            "ok": True,
            "journal_mode": db.effective_journal_mode,
            "synchronous": db.effective_synchronous,
            "dataset_version": db.get_dataset_version(),
        }

    @app.post("/api/v1/env/batch")
    async def post_env_batch(
        request: Request,
        authorization: Optional[str] = Header(default=None),
    ):
        token = _extract_bearer(authorization)
        bound_device_id = _verify_ingest_token(token, cfg)

        raw_body = await request.body()
        if len(raw_body) > cfg.max_body_bytes:
            raise HTTPException(status_code=413, detail="payload_too_large")

        try:
            payload = json.loads(raw_body.decode("utf-8"))
        except Exception as exc:
            raise HTTPException(status_code=400, detail="invalid_json") from exc

        if not isinstance(payload, dict):
            raise HTTPException(status_code=400, detail="payload_must_be_object")

        device_id = str(payload.get("device_id", "")).strip()
        if not device_id or device_id != bound_device_id:
            raise HTTPException(status_code=403, detail="device_id_mismatch")

        points = payload.get("points")
        try:
            return await asyncio.to_thread(
                ingest_batch, db, cfg, device_id, points, _now()
            )
        except BatchValidationError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @app.get("/api/v1/env/since")
    async def get_env_since(
        device_id: str = Query(..., min_length=1, max_length=64),
        after_id: int = Query(0, ge=0),
        limit: int = Query(2000, ge=1, le=2000),
        min_ts: Optional[int] = Query(default=None, ge=0),
        max_id: Optional[int] = Query(default=None, ge=0),
        authorization: Optional[str] = Header(default=None),
    ):
        _verify_read_token(_extract_bearer(authorization), cfg)
        return await _run_bounded_read(
            lambda: query_since(
                db, cfg, device_id, after_id=after_id, limit=limit,
                min_ts=min_ts, max_id=max_id, now_ts=_now(),
            )
        )

    @app.get("/api/v1/env/latest")
    async def get_env_latest(
        device_id: str = Query(..., min_length=1, max_length=64),
        authorization: Optional[str] = Header(default=None),
    ):
        _verify_read_token(_extract_bearer(authorization), cfg)
        return await _run_bounded_read(
            lambda: query_latest(db, device_id, now_ts=_now())
        )

    @app.get("/api/v1/env/summary")
    async def get_env_summary(
        device_id: str = Query(..., min_length=1, max_length=64),
        hours: int = Query(24, ge=1, le=720),
        tz: str = Query("Asia/Shanghai", min_length=1, max_length=64),
        start_ts: Optional[int] = Query(default=None, ge=0),
        end_ts: Optional[int] = Query(default=None, ge=0),
        authorization: Optional[str] = Header(default=None),
    ):
        _verify_read_token(_extract_bearer(authorization), cfg)
        try:
            return await _run_bounded_read(
                lambda: query_summary(
                    db, cfg, device_id, hours=hours, tz_name=tz,
                    now_ts=_now(), start_ts=start_ts, end_ts=end_ts,
                )
            )
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    @app.get("/api/v1/env/series")
    async def get_env_series(
        device_id: str = Query(..., min_length=1, max_length=64),
        range_key: str = Query("24h", alias="range"),
        tz: str = Query("Asia/Shanghai", min_length=1, max_length=64),
        start_ts: Optional[int] = Query(default=None, ge=0),
        end_ts: Optional[int] = Query(default=None, ge=0),
        bucket_sec: Optional[int] = Query(default=None, ge=5, le=86400),
        authorization: Optional[str] = Header(default=None),
    ):
        _verify_read_token(_extract_bearer(authorization), cfg)
        try:
            return await _run_bounded_read(
                lambda: query_series(
                    db, cfg, device_id, range_key=range_key, tz_name=tz,
                    now_ts=_now(), start_ts=start_ts, end_ts=end_ts,
                    bucket_sec=bucket_sec,
                )
            )
        except ValueError as exc:
            raise HTTPException(status_code=400, detail=str(exc)) from exc

    return app


def create_app_from_env() -> FastAPI:
    logging.basicConfig(
        level=logging.INFO,
        format="%(asctime)s %(levelname)s %(name)s %(message)s",
    )
    return create_app()

