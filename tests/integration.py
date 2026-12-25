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
seed_event = str(uuid4())
tribe = store.seed(island, 8888, initial, seed_event)
assert store.seed(island, 8888, initial, seed_event) == tribe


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
    assert status == 200 and body["protocol"] == 2
    return next(row for row in body["tribes"] if row["id"] == tribe)


assert api(island, "snapshot", token="wrong")[0] == 403
assert snapshot(island)["local_id"] == 8888
assert snapshot(extinction)["local_id"] is None
with ThreadPoolExecutor(2) as pool:
    attempts = list(pool.map(lambda _: api(extinction, "reserve", {"tribe": tribe, "account": member}), range(2)))
assert sorted(status for status, _ in attempts) == [200, 409]
ticket = next(body["reservation"] for status, body in attempts if status == 200)
assert api(extinction, "reserve", {"tribe": tribe, "account": member, "reservation": ticket}) == (
    200, {"reservation": ticket},
)
assert api(extinction, "reserve", {"tribe": tribe, "account": member, "reservation": ticket.upper()}) == (
    200, {"reservation": ticket.upper()},
)
assert api(extinction, "release", {"tribe": tribe, "reservation": str(uuid4())})[0] == 409
for _ in range(2):
    assert api(extinction, "release", {"tribe": tribe, "reservation": ticket})[0] == 200
assert snapshot(extinction)["pending"] is False
new_ticket = str(uuid4()).upper()
assert api(extinction, "reserve", {"tribe": tribe, "account": member, "reservation": new_ticket}) == (
    200, {"reservation": new_ticket},
)
assert api(extinction, "release", {"tribe": tribe, "reservation": ticket})[0] == 409
ticket = new_ticket
assert api(extinction, "bind", {"tribe": tribe, "local_id": 9999, "reservation": "bad"})[0] == 409
for spelling in (ticket, ticket.lower()):
    assert api(extinction, "bind", {"tribe": tribe, "local_id": 9999, "reservation": spelling})[0] == 200
assert api(extinction, "bind", {"tribe": tribe, "local_id": 9998})[0] == 409
assert api(extinction, "release", {"tribe": tribe})[0] == 409
second = store.seed(island, 8889, {"name": "Other tribe", "ranks": [], "members": {
    "c" * 32: {"role": "owner", "rank": 255, "survivor": 113},
}})
assert api(extinction, "bind", {"tribe": second, "local_id": 9999})[0] == 409
assert snapshot(extinction)["local_id"] == 9999

settings = {"dino_ownership": 0, "dino_taming": 0, "structure_ownership": 0, "dino_unclaim_admin_only": 0}
own = {"tribe": tribe, "local_id": 8888, "settings": settings}
assert api(island, "ownership", own)[0] == 200
assert snapshot(island)["ownership_mismatches"] == []
other = own | {"local_id": 9999, "settings": settings | {"dino_ownership": 1}}
assert api(extinction, "ownership", other | {"local_id": 9998})[0] == 409
assert api(extinction, "ownership", other)[0] == 200
assert snapshot(island)["ownership_mismatches"] == [extinction]
assert snapshot(extinction)["ownership_mismatches"] == [island]
assert api(extinction, "ownership", other | {"settings": settings})[0] == 200
assert snapshot(island)["ownership_mismatches"] == []
new = deepcopy(initial)
new["members"][member]["role"] = "admin"
change = {"tribe": tribe, "revision": 1, "roster": new, "actor": owner, "event": str(uuid4())}
assert api(extinction, "commit", change | {"actor": member})[0] == 409
assert api(extinction, "commit", change) == (200, {"revision": 2})
assert api(extinction, "commit", change) == (200, {"revision": 2})
assert snapshot(island)["roster"] == new and snapshot(extinction)["roster"] == new
assert api(extinction, "commit", change | {"event": str(uuid4())})[0] == 409

renamed = initial | {"name": "Renamed from the first revision"}
rename = change | {"roster": renamed, "event": str(uuid4()), "rebase": True, "local_id": 8888}
assert api(island, "commit", rename | {"local_id": 8889})[0] == 409
assert api(island, "commit", rename) == (200, {"revision": 3})
merged = new | {"name": renamed["name"]}
assert snapshot(island)["roster"] == snapshot(extinction)["roster"] == merged
assert api(island, "commit", rename) == (200, {"revision": 3})
overlap = rename | {"roster": initial | {"name": "Conflicting name"}, "event": str(uuid4())}
assert api(island, "commit", overlap)[0] == 409
noop = rename | {"revision": 3, "roster": merged, "event": str(uuid4())}
assert api(island, "commit", noop) == (200, {"revision": 3})

leave = deepcopy(merged)
del leave["members"][member]
assert api(island, "commit", change | {"revision": 3, "roster": leave,
                                       "event": str(uuid4())}) == (200, {"revision": 4})
assert api(island, "commit", noop) == (200, {"revision": 3})
assert member not in snapshot(extinction)["roster"]["members"]
with store.connect() as connection, connection.cursor() as cursor:
    for table in ("tribe_events","map_links","tribe_members"):
        cursor.execute(f"DELETE FROM {table} WHERE tribe_id IN (%s,%s)", (tribe,second))
    cursor.execute("DELETE FROM tribes WHERE id IN (%s,%s)",(tribe,second))
    connection.commit()
print("PASS: interrupted joins, safe binding, ownership warnings, roster replay, "
      "concurrent edit merging, conflict detection, role enforcement, and member removal.")
