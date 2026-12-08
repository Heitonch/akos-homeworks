import logging
import os
import sqlite3
import time
from contextlib import closing

import pika
from pydantic import ValidationError

from market.contracts import PaymentRequest, PaymentResult
from market.orders import apply_result
from market.payments import process_payment
from market.storage import database, initialize

REQUESTS = "payment.requests"
RESULTS = "payment.results"
ROUTES = {
    "orders": (REQUESTS, RESULTS, PaymentResult, apply_result),
    "payments": (RESULTS, REQUESTS, PaymentRequest, process_payment),
}


def connection():
    url = os.getenv("BROKER_URL", "amqp://market:market-demo@broker:5672/%2F")
    params = pika.URLParameters(url)
    params.heartbeat = 90
    params.blocked_connection_timeout = 30
    return pika.BlockingConnection(params)


def declare_queues(channel):
    for queue in (REQUESTS, RESULTS):
        channel.queue_declare(queue=queue + ".invalid", durable=True)
        channel.queue_declare(queue=queue, durable=True, arguments={
            "x-dead-letter-exchange": "", "x-dead-letter-routing-key": queue + ".invalid"
        })


def publish_pending(channel, destination):
    with database() as db:
        pending = db.execute("SELECT id,message FROM outbox WHERE sent=0 ORDER BY rowid LIMIT 32").fetchall()
    for row in pending:
        channel.basic_publish(
            exchange="", routing_key=destination, mandatory=True, body=row["message"].encode(),
            properties=pika.BasicProperties(message_id=row["id"], delivery_mode=2,
                                            content_type="application/json"),
        )
        with database(write=True) as db:
            db.execute("UPDATE outbox SET sent=1 WHERE id=?", (row["id"],))


def run(service):
    destination, source, model, handle = ROUTES[service]

    def consume(channel, delivery, properties, body):
        try:
            event = model.model_validate_json(body)
            if not properties.message_id:
                raise ValueError("Missing message_id")
        except (ValidationError, ValueError):
            logging.exception("Invalid event from %s", source)
            channel.basic_reject(delivery.delivery_tag, requeue=False)
            return
        handle(properties.message_id, event)
        channel.basic_ack(delivery.delivery_tag)

    with closing(connection()) as broker:
        channel = broker.channel()
        declare_queues(channel)
        channel.confirm_delivery()
        channel.basic_qos(prefetch_count=1)
        channel.basic_consume(source, consume, auto_ack=False)
        while True:
            broker.process_data_events(time_limit=0.1)
            publish_pending(channel, destination)


if __name__ == "__main__":
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    logging.getLogger("pika").setLevel(logging.WARNING)
    service = os.environ["SERVICE"]
    while True:
        try:
            initialize(service)
            run(service)
        except (pika.exceptions.AMQPError, sqlite3.OperationalError, OSError):
            logging.exception("Worker %s will reconnect", service)
            time.sleep(2)
