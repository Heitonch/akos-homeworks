from contextlib import asynccontextmanager
from typing import Annotated

from fastapi import FastAPI, Header
from market.storage import database, initialize

User = Annotated[str, Header(alias="X-User-Id", min_length=1, max_length=128, pattern=r"^\S+$")]


def make_app(service):
    @asynccontextmanager
    async def lifespan(app):
        initialize(service)
        yield

    app = FastAPI(title=f"VyshMarket · {service}", lifespan=lifespan,
                  docs_url=None, redoc_url=None, openapi_url=None)

    @app.get("/health")
    def health():
        with database() as db:
            db.execute("SELECT id FROM outbox LIMIT 1").fetchone()
        return {"status": "ok"}

    return app
