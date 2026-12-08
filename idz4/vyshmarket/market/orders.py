from uuid import uuid4

from fastapi import HTTPException

from market.api import User, make_app
from market.contracts import NewOrder, PaymentRequest, PaymentResult
from market.storage import database, enqueue, first_delivery

app = make_app("orders")


@app.post("/orders", status_code=201)
def create_order(body: NewOrder, user: User):
    order_id = str(uuid4())
    with database(write=True) as db:
        db.execute("INSERT INTO orders(id,user_id,amount,description) VALUES (?,?,?,?)",
                   (order_id, user, body.amount, body.description))
        enqueue(db, PaymentRequest(order_id=order_id, user_id=user, amount=body.amount))
        return dict(db.execute("SELECT * FROM orders WHERE id=?", (order_id,)).fetchone())


@app.get("/orders")
def list_orders(user: User):
    with database() as db:
        return [dict(row) for row in db.execute(
            "SELECT * FROM orders WHERE user_id=? ORDER BY rowid DESC", (user,))]


@app.get("/orders/{order_id}")
def get_order(order_id: str, user: User):
    with database() as db:
        row = db.execute("SELECT * FROM orders WHERE id=? AND user_id=?", (order_id, user)).fetchone()
        if row is None:
            raise HTTPException(404, "Заказ не найден")
        return dict(row)


def apply_result(event_id: str, event: PaymentResult):
    with database(write=True) as db:
        if first_delivery(db, event_id):
            db.execute("UPDATE orders SET status=?,reason=? WHERE id=? AND status='NEW'",
                       (event.status, event.reason, event.order_id))
