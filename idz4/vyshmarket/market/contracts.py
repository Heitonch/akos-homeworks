from typing import Annotated, Literal

from pydantic import BaseModel, ConfigDict, Field, StringConstraints

MAX_BALANCE = 2**63 - 1
Amount = Annotated[int, Field(strict=True, gt=0, le=MAX_BALANCE)]
UserName = Annotated[str, StringConstraints(strip_whitespace=True, min_length=1, max_length=128)]
Description = Annotated[str, StringConstraints(strip_whitespace=True, min_length=1, max_length=500)]


class TopUp(BaseModel):
    model_config = ConfigDict(extra="forbid")
    amount: Amount


class NewOrder(TopUp):
    description: Description


class PaymentRequest(BaseModel):
    order_id: str
    user_id: UserName
    amount: Amount


class PaymentResult(BaseModel):
    order_id: str
    status: Literal["FINISHED", "CANCELLED"]
    reason: Literal["ACCOUNT_NOT_FOUND", "INSUFFICIENT_FUNDS"] | None = None
