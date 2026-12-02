# Errors

`ApiException` has three values:

| Method | Meaning |
| :-- | :-- |
| `code()` | a stable reason such as `TERMINAL_INSTANCE_NOT_FOUND`, or the gRPC status name |
| `statusCode()` | the gRPC status |
| `message()` | the text of the service |

`TradeOutcomeUnknown` is an `ApiException` with the code `TRADE_OUTCOME_UNKNOWN`. See [Trading safely](trading_safety.md).

| Code | What to do |
| :-- | :-- |
| `TERMINAL_INSTANCE_NOT_FOUND` | the connection id is not known: connect again |
| `API_KEY_INVALID`, `API_KEY_READ_ONLY` | check your key at mrpc.pro/my |
| `GRANT_NOT_FOUND` | sign in again |
| `REAUTHENTICATION_REQUIRED`, `HTTP_401`, `HTTP_403`, `CH_ACCESS_TOKEN_INVALID`, `OA_AUTH_TOKEN_EXPIRED` | the sign-in at the broker has ended: sign in again |
| `OAUTH_PENDING` | the person has not finished the browser sign-in yet |
| `OAUTH_ACCESS_DENIED` and other `OAUTH_` codes | the browser sign-in ended: begin again |
| `SESSION_LIMIT_REACHED` | too many open connections: disconnect some |
| `CONNECTION_CHANGED` | the connection id was used for another account meanwhile; nothing was sent |
| `AMBIGUOUS_REQUEST_ID` | the request id was used on several connections: say which one you mean |
| `CONNECTION_ID_IN_USE` | the id belongs to another account: use another GUID |
| `TRIAL_EXPIRED`, `TRIAL_ACCOUNT_LIMIT` | the trial is over: use your own API key |
| `RATE_LIMITED`, `AUTHORITY_BUSY` | wait and ask again |
| `SYMBOL_NOT_FOUND` | the name is not one of `symbols()` |
| `SYMBOL_AMBIGUOUS` | several names fit: use the exact name or `symbolById` |
| `POSITION_NOT_FOUND` | `close` found no open position with this id; nothing was sent |
| `POSITION_SIZE_UNKNOWN` | the provider did not send the size of the position; nothing was sent |
| `REQUIRED_MARGIN_UNSUPPORTED` | this provider cannot tell the margin |
| `TRADE_OUTCOME_UNKNOWN` | call `resolveOutcome`, then check your positions |
| `EMPTY_REPLY`, `BAD_RESPONSE` | the service sent an answer that cannot be used |
| `CLIENT_CLOSED` | you closed this account object |
| `CANCELLED` | you cancelled the call |

The code is the reason the service sent. Without a reason it is the name of the gRPC status, for example `UNAVAILABLE`.
Every exception of a trading call also has `clientRequestId()` and `connectionId()`.

Wrong arguments throw `std::invalid_argument` before anything is sent.
