import os
import sqlite3
from contextlib import contextmanager
from uuid import uuid4

COMMON = """
CREATE TABLE IF NOT EXISTS outbox (
    id TEXT PRIMARY KEY, message TEXT NOT NULL, sent INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS pending_messages ON outbox(sent);
CREATE TABLE IF NOT EXISTS inbox (id TEXT PRIMARY KEY);
"""
SCHEMAS = {
    "orders": """
        CREATE TABLE IF NOT EXISTS orders (
            id TEXT PRIMARY KEY, user_id TEXT NOT NULL, amount INTEGER NOT NULL CHECK(amount > 0),
            description TEXT NOT NULL, status TEXT NOT NULL DEFAULT 'NEW'
            CHECK(status IN ('NEW','FINISHED','CANCELLED')), reason TEXT
        );
        CREATE INDEX IF NOT EXISTS user_orders ON orders(user_id);
    """,
    "payments": """
        CREATE TABLE IF NOT EXISTS accounts (
            user_id TEXT PRIMARY KEY, balance INTEGER NOT NULL DEFAULT 0 CHECK(balance >= 0)
        );
        CREATE TABLE IF NOT EXISTS charges (
            order_id TEXT PRIMARY KEY, status TEXT NOT NULL, reason TEXT
        );
    """,
}


@contextmanager
def database(write=False):
    db = sqlite3.connect(os.environ["DB_PATH"], timeout=30, isolation_level=None)
    db.row_factory = sqlite3.Row
    try:
        if write:
            db.execute("BEGIN IMMEDIATE")
        yield db
        db.commit()
    finally:
        db.close()  # An uncommitted transaction is rolled back.


def initialize(service):
    with database() as db:
        db.execute("PRAGMA journal_mode=WAL")
        db.executescript(COMMON + SCHEMAS[service])


def enqueue(db, event):
    db.execute("INSERT INTO outbox(id, message) VALUES (?, ?)",
               (str(uuid4()), event.model_dump_json()))


def first_delivery(db, event_id):
    return db.execute("INSERT OR IGNORE INTO inbox VALUES (?)", (event_id,)).rowcount == 1
