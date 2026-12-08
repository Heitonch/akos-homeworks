"""Integration tests against a running Compose project (see README)."""
import json
import os
import subprocess
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

BASE = os.getenv("MARKET_URL", "http://127.0.0.1:8080")


def request(method, path, user, body=None):
    data = json.dumps(body).encode() if body is not None else None
    headers = {"Content-Type": "application/json", "X-User-Id": user}
    req = Request(BASE + path, data=data, headers=headers, method=method)
    try:
        with urlopen(req, timeout=15) as response:
            return response.status, json.load(response)
    except HTTPError as error:
        return error.code, json.load(error)


def compose_python(service, source, *args):
    return subprocess.check_output(["docker", "compose", "exec", "-T", service,
                                    "python", "-c", source, *args], text=True).strip()


class MarketTests(unittest.TestCase):
    def setUp(self):
        self.user = str(uuid4())

    def call(self, method, path, expected, body=None):
        code, result = request(method, path, self.user, body)
        self.assertEqual(code, expected, result)
        return result

    def order(self, amount):
        order = self.call("POST", "/orders", 201, {"description": "Ежедневник", "amount": amount})
        self.assertEqual(order["status"], "NEW")
        return order["id"]

    def settled(self, order_id):
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            order = self.call("GET", "/orders/" + order_id, 200)
            if order["status"] != "NEW":
                return order
            time.sleep(0.1)
        self.fail(f"Заказ {order_id} остался NEW")

    def test_api_and_declines(self):
        self.call("GET", "/accounts/balance", 404)
        self.assertEqual(self.settled(self.order(1))["reason"], "ACCOUNT_NOT_FOUND")
        self.call("POST", "/accounts", 201)
        self.call("POST", "/accounts", 409)
        self.call("POST", "/accounts/top-ups", 422, {"amount": 0})
        self.call("POST", "/orders", 422, {"description": "Товар", "amount": 1.5})
        order_id = self.order(1200)
        order = self.settled(order_id)
        self.assertEqual((order["status"], order["reason"]), ("CANCELLED", "INSUFFICIENT_FUNDS"))
        self.assertEqual(self.call("GET", "/accounts/balance", 200)["balance"], 0)
        self.assertEqual(len(self.call("GET", "/orders", 200)), 2)
        stranger = str(uuid4())
        self.assertEqual(request("GET", "/orders/" + order_id, stranger)[0], 404)
        self.assertEqual(request("GET", "/orders", stranger), (200, []))

    def test_concurrent_money_operations(self):
        self.call("POST", "/accounts", 201)
        with ThreadPoolExecutor(max_workers=10) as pool:
            list(pool.map(lambda _: self.call("POST", "/accounts/top-ups", 200, {"amount": 100}),
                          range(20)))
            self.assertEqual(self.call("GET", "/accounts/balance", 200)["balance"], 2000)
            ids = list(pool.map(lambda _: self.order(300), range(10)))
        statuses = [self.settled(i)["status"] for i in ids]
        self.assertEqual(statuses.count("FINISHED"), 6)
        self.assertEqual(statuses.count("CANCELLED"), 4)
        self.assertEqual(self.call("GET", "/accounts/balance", 200)["balance"], 200)

    def test_broker_duplicates(self):
        self.call("POST", "/accounts", 201)
        self.call("POST", "/accounts/top-ups", 200, {"amount": 1000})
        order_id = self.order(300)
        self.assertEqual(self.settled(order_id)["status"], "FINISHED")
        # Repeat the original envelope, then the same business event with a new ID.
        new_id = str(uuid4())
        compose_python("orders-worker", """
import sys, pika
from market.storage import database
from market.worker import connection, REQUESTS
with database() as db:
    row = db.execute("SELECT id,message FROM outbox WHERE json_extract(message,'$.order_id')=?",
                     (sys.argv[1],)).fetchone()
with connection() as conn:
    channel = conn.channel()
    channel.confirm_delivery()
    for msg_id in (row['id'], sys.argv[2]):
        channel.basic_publish('', REQUESTS, row['message'],
                              pika.BasicProperties(message_id=msg_id, delivery_mode=2), mandatory=True)
""", order_id, new_id)
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            seen = compose_python("payments-worker", """
import sys
from market.storage import database
with database() as db:
    print(db.execute("SELECT count(*) FROM inbox WHERE id=?", (sys.argv[1],)).fetchone()[0])
""", new_id)
            if seen == "1":
                break
            time.sleep(0.1)
        self.assertEqual(seen, "1")
        self.assertEqual(self.call("GET", "/accounts/balance", 200)["balance"], 700)
        self.assertEqual(self.settled(order_id)["status"], "FINISHED")
