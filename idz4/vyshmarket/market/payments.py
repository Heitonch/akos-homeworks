from fastapi import HTTPException

from market.api import User, make_app
from market.contracts import MAX_BALANCE, PaymentRequest, PaymentResult, TopUp
from market.storage import database, enqueue, first_delivery

app = make_app("payments")


def account(db, user):
    row = db.execute("SELECT * FROM accounts WHERE user_id=?", (user,)).fetchone()
    if row is None:
        raise HTTPException(404, "Счёт не найден")
    return dict(row)


@app.post("/accounts", status_code=201)
def create_account(user: User):
    with database(write=True) as db:
        if not db.execute("INSERT OR IGNORE INTO accounts(user_id) VALUES (?)", (user,)).rowcount:
            raise HTTPException(409, "Счёт уже существует")
        return account(db, user)


@app.post("/accounts/top-ups")
def top_up(body: TopUp, user: User):
    with database(write=True) as db:
        if not db.execute("UPDATE accounts SET balance=balance+? WHERE user_id=? AND balance<=?",
                          (body.amount, user, MAX_BALANCE - body.amount)).rowcount:
            account(db, user)
            raise HTTPException(409, "Превышен максимальный баланс")
        return account(db, user)


@app.get("/accounts/balance")
def balance(user: User):
    with database() as db:
        return account(db, user)


def process_payment(event_id: str, event: PaymentRequest):
    with database(write=True) as db:
        if not first_delivery(db, event_id):
            return
        if db.execute("SELECT 1 FROM charges WHERE order_id=?", (event.order_id,)).fetchone():
            return
        debited = db.execute("UPDATE accounts SET balance=balance-? WHERE user_id=? AND balance>=?",
                             (event.amount, event.user_id, event.amount)).rowcount
        reason = None
        if not debited:
            exists = db.execute("SELECT 1 FROM accounts WHERE user_id=?", (event.user_id,)).fetchone()
            reason = "INSUFFICIENT_FUNDS" if exists else "ACCOUNT_NOT_FOUND"
        result = PaymentResult(order_id=event.order_id,
                               status="FINISHED" if debited else "CANCELLED", reason=reason)
        db.execute("INSERT INTO charges VALUES (?,?,?)", (event.order_id, result.status, reason))
        enqueue(db, result)
