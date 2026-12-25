"""Exercise roster changes against a dedicated MariaDB test schema."""

from concurrent.futures import ThreadPoolExecutor
from copy import deepcopy
import json
from pathlib import Path
import sys
from urllib.error import HTTPError
from urllib.request import Request, urlopen
from uuid import uuid4

from store import Store


cfg = json.loads(Path(sys.argv[1]).read_text())
store = Store(cfg["database"])
island, extinction = "island", "extinction"
owner, member = "a" * 32, "b" * 32
initial = {"name": "Test example", "ranks": [], "members": {
    owner: {"role": "owner", "rank": 255, "survivor": 111},
    member: {"role": "member", "rank": 255, "survivor": 112},
}}
tribe = store.seed(island, 8888, initial)


def api(map_id, action, payload=None, token=None):
    supplied = token if token is not None else cfg["tokens"][map_id]
    request = Request(f"http://127.0.0.1:{cfg['port']}/v1/{map_id}/{action}",
                      json.dumps(payload or {}).encode(),
                      {"Authorization": f"Bearer {supplied}", "Content-Type": "application/json"})
    try:
        with urlopen(request, timeout=10) as response:
            return response.status, json.load(response)
    except HTTPError as err:
        return err.code, json.load(err)


def snapshot(map_id):
    status, body = api(map_id, "snapshot")
    assert status == 200
    return next(row for row in body["tribes"] if row["id"] == tribe)


assert api(island, "snapshot", token="wrong")[0] == 403
assert snapshot(island)["local_id"] == 8888
assert snapshot(extinction)["local_id"] is None
with ThreadPoolExecutor(2) as pool:
    attempts = list(pool.map(lambda _: api(extinction, "reserve", {"tribe": tribe, "account": member}), range(2)))
assert sorted(status for status, _ in attempts) == [200, 409]
ticket = next(body["reservation"] for status, body in attempts if status == 200)
assert api(extinction, "bind", {"tribe": tribe, "local_id": 9999, "reservation": "bad"})[0] == 409
for _ in range(2):
    assert api(extinction, "bind", {"tribe": tribe, "local_id": 9999, "reservation": ticket})[0] == 200
assert api(extinction, "bind", {"tribe": tribe, "local_id": 9998})[0] == 409
new = deepcopy(initial)
new["members"][member]["role"] = "admin"
change = {"tribe": tribe, "revision": 1, "roster": new, "actor": owner, "event": str(uuid4())}
assert api(extinction, "commit", change | {"actor": member})[0] == 409
assert api(extinction, "commit", change) == (200, {"revision": 2})
assert api(extinction, "commit", change) == (200, {"revision": 2})
assert snapshot(island)["roster"] == new and snapshot(extinction)["roster"] == new
assert api(extinction, "commit", change | {"event": str(uuid4())})[0] == 409

leave = deepcopy(new)
del leave["members"][member]
assert api(island, "commit", change | {"revision": 2, "roster": leave,
                                       "event": str(uuid4())}) == (200, {"revision": 3})
assert member not in snapshot(extinction)["roster"]["members"]
with store.connect() as connection, connection.cursor() as cursor:
    for table in ("tribe_events","map_links","tribe_members"):
        cursor.execute(f"DELETE FROM {table} WHERE tribe_id=%s", (tribe,))
    cursor.execute("DELETE FROM tribes WHERE id=%s",(tribe,))
    connection.commit()
print("PASS: authentication, single reservation, safe binding, two-map revision propagation, "
      "role enforcement, stale and duplicate edits, and roster removal.")
