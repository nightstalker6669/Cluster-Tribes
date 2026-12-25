"""Canonical cluster rosters and explicit map bindings."""

import json
import re
import uuid

import pymysql


class Conflict(Exception):
    """The requested change conflicts with current cluster state."""


def account(value):
    if not isinstance(value, str) or not re.fullmatch(r"[0-9a-f]{32}", value):
        raise ValueError("invalid EOS account ID")
    return value


def native_id(value):
    if type(value) is not int or not 0 < value < 2**31:
        raise ValueError("invalid native tribe or survivor ID")
    return value


def clean_roster(data):
    if not isinstance(data, dict):
        raise ValueError("invalid roster")
    name = data["name"]
    if not isinstance(name, str) or not 1 <= len(name.strip()) <= 80:
        raise ValueError("invalid tribe name")
    if not isinstance(data["members"], dict) or not 1 <= len(data["members"]) <= 1000:
        raise ValueError("invalid membership")
    if not isinstance(data["ranks"], list) or len(data["ranks"]) > 255:
        raise ValueError("invalid rank definitions")
    ranks = []
    for rank in data["ranks"]:
        label, numbers, flags = rank["name"], rank["numbers"], rank["flags"]
        if (not isinstance(label, str) or len(label) > 80
                or not isinstance(numbers, list) or len(numbers) != 14
                or any(type(n) is not int or not 0 <= n <= 255 for n in numbers)
                or not isinstance(flags, list) or len(flags) != 13
                or any(type(f) is not bool for f in flags)):
            raise ValueError("invalid rank permissions")
        ranks.append({"name": label, "numbers": numbers[:], "flags": flags[:]})
    members = {}
    for key, member in data["members"].items():
        role, rank = member["role"], member["rank"]
        if role not in ("owner", "admin", "member") or type(rank) is not int or (
            rank != 255 and not 0 <= rank < len(ranks)
        ):
            raise ValueError("invalid member rank or role")
        members[account(key)] = {"role": role, "rank": rank, "survivor": native_id(member["survivor"])}
    if sum(m["role"] == "owner" for m in members.values()) != 1:
        raise ValueError("a tribe must have one owner")
    return {"name": name.strip(), "members": members, "ranks": ranks}


def merge_roster(base, current, proposed):
    def rank_edits(other):
        return any(member["rank"] != (base["members"].get(eos) or {"rank": 255})["rank"]
                   for eos, member in other["members"].items())

    def merge(previous, now, desired):
        if desired == previous:
            return now
        if now == previous or now == desired:
            return desired
        raise Conflict("overlapping roster edits")

    if current["ranks"] != proposed["ranks"] and (
        (current["ranks"] != base["ranks"] and rank_edits(proposed)) or
        (proposed["ranks"] != base["ranks"] and rank_edits(current))
    ):
        raise Conflict("rank definitions changed while member ranks were edited")
    merged = {key: merge(base[key], current[key], proposed[key]) for key in ("name", "ranks")}
    old, live, new = (r["members"] for r in (base, current, proposed))
    merged["members"] = {}
    for eos in sorted(old.keys() | live.keys() | new.keys()):
        previous, now, desired = old.get(eos), live.get(eos), new.get(eos)
        if previous is not None and now is not None and desired is not None:
            member = {key: merge(previous[key], now[key], desired[key]) for key in previous}
        else:
            member = merge(previous, now, desired)
        if member is not None:
            merged["members"][eos] = member
    try:
        return clean_roster(merged)
    except ValueError as error:
        raise Conflict("combined roster is invalid") from error


class Store:
    def __init__(self, settings):
        self.settings = settings

    def connect(self):
        return pymysql.connect(**self.settings, charset="utf8mb4", connect_timeout=3,
                               read_timeout=3, write_timeout=3)

    def snapshot(self, map_id):
        with self.connect() as db, db.cursor() as cursor:
            cursor.execute(
                "SELECT t.id,t.revision,t.roster,l.local_id,(l.reservation IS NOT NULL) "
                "FROM tribes t LEFT JOIN map_links l ON l.tribe_id=t.id AND l.map_id=%s ORDER BY t.id",
                (map_id,),
            )
            rows = [
                {"id": tribe, "revision": revision, "roster": json.loads(roster),
                 "local_id": local, "pending": bool(pending)}
                for tribe, revision, roster, local, pending in cursor.fetchall()
            ]
            cursor.execute("SELECT tribe_id,map_id,settings FROM map_ownership ORDER BY map_id")
            ownership = {}
            for tribe, map_key, settings in cursor:
                ownership.setdefault(tribe, {})[map_key] = json.loads(settings)
            for row in rows:
                settings = ownership.get(row["id"], {})
                local = settings.get(map_id)
                row["ownership_mismatches"] = [
                    key for key, value in settings.items() if local is not None and value != local
                ]
            return rows

    def seed(self, map_id, local_id, roster, event=None):
        local_id, roster = native_id(local_id), clean_roster(roster)
        event = str(uuid.UUID(event)) if event is not None else str(uuid.uuid4())
        with self.connect() as db, db.cursor() as cursor:
            cursor.execute("SELECT tribe_id,map_id,action FROM tribe_events WHERE event_id=%s", (event,))
            done = cursor.fetchone()
            if done:
                cursor.execute("SELECT local_id FROM map_links WHERE map_id=%s AND tribe_id=%s",
                               (map_id, done[0]))
                if done[1:] != (map_id, "seed") or cursor.fetchone() != (local_id,):
                    raise Conflict("seed event ID already used")
                return done[0]
            cursor.execute("INSERT INTO tribes(roster) VALUES(%s)", (json.dumps(roster),))
            tribe = cursor.lastrowid
            cursor.executemany("INSERT INTO tribe_members VALUES(%s,%s)",
                               [(eos, tribe) for eos in roster["members"]])
            cursor.execute("INSERT INTO map_links(map_id,tribe_id,local_id) VALUES(%s,%s,%s)",
                           (map_id, tribe, local_id))
            cursor.execute("INSERT INTO tribe_events(tribe_id,revision,actor,map_id,action,event_id) "
                           "VALUES(%s,1,'console',%s,'seed',%s)", (tribe, map_id, event))
            cursor.execute("INSERT INTO roster_versions VALUES(%s,1,%s)", (tribe, json.dumps(roster)))
            db.commit()
            return tribe

    def reserve(self, map_id, tribe, eos, token=None):
        # Store one canonical UUID, and echo the caller's ticket for its journal.
        ticket = token if token is not None else str(uuid.uuid4())
        token = str(uuid.UUID(ticket))
        with self.connect() as db, db.cursor() as cursor:
            roster = self._locked_roster(cursor, tribe)
            eos = account(eos)
            cursor.execute("SELECT local_id,reservation FROM map_links WHERE map_id=%s AND tribe_id=%s",
                           (map_id, tribe))
            row = cursor.fetchone()
            if row == (None, token):
                return ticket
            if row:
                raise Conflict("map is already linked or awaiting review")
            if eos not in roster["members"]:
                raise Conflict("player is not a member")
            cursor.execute("INSERT INTO map_links(map_id,tribe_id,reservation) VALUES(%s,%s,%s)",
                           (map_id, tribe, token))
            db.commit()
            return ticket

    def release(self, map_id, tribe, token=None):
        if token is not None:
            token = str(uuid.UUID(token))
        with self.connect() as db, db.cursor() as cursor:
            self._locked_roster(cursor, tribe)
            cursor.execute("SELECT local_id,reservation FROM map_links WHERE map_id=%s AND tribe_id=%s",
                           (map_id, tribe))
            row = cursor.fetchone()
            if row is None:
                return
            if row[0] is not None or (token is not None and token != row[1]):
                raise Conflict("map already linked or reservation changed")
            cursor.execute("DELETE FROM map_links WHERE map_id=%s AND tribe_id=%s", (map_id, tribe))
            db.commit()

    def bind(self, map_id, tribe, local_id, token=None):
        local_id = native_id(local_id)
        if token is not None:
            try:
                token = str(uuid.UUID(token))
            except ValueError as error:
                raise Conflict("invalid map reservation") from error
        with self.connect() as db, db.cursor() as cursor:
            self._locked_roster(cursor, tribe)
            cursor.execute("SELECT local_id,reservation FROM map_links WHERE map_id=%s AND tribe_id=%s",
                           (map_id, tribe))
            row = cursor.fetchone()
            if row and row[0] == local_id:
                return
            if row and row[0] is not None:
                raise Conflict("map already has a different binding")
            if token is not None and (row is None or token != row[1]):
                raise Conflict("invalid map reservation")
            if row is None:
                cursor.execute("INSERT INTO map_links(map_id,tribe_id,local_id) VALUES(%s,%s,%s)",
                               (map_id, tribe, local_id))
            else:
                cursor.execute("UPDATE map_links SET local_id=%s,reservation=NULL WHERE map_id=%s AND tribe_id=%s",
                               (local_id, map_id, tribe))
            db.commit()

    def report_ownership(self, map_id, tribe, local_id, settings):
        local_id = native_id(local_id)
        keys = {"dino_ownership", "dino_taming", "structure_ownership", "dino_unclaim_admin_only"}
        if not isinstance(settings, dict) or settings.keys() != keys or any(
            type(value) is not int or not -1 <= value <= 255 for value in settings.values()
        ):
            raise ValueError("invalid ownership settings")
        with self.connect() as db, db.cursor() as cursor:
            self._locked_roster(cursor, tribe)
            cursor.execute("SELECT local_id FROM map_links WHERE map_id=%s AND tribe_id=%s", (map_id, tribe))
            if cursor.fetchone() != (local_id,):
                raise Conflict("map binding changed")
            cursor.execute("INSERT INTO map_ownership VALUES(%s,%s,%s) "
                           "ON DUPLICATE KEY UPDATE settings=VALUES(settings)", (map_id, tribe, json.dumps(settings)))
            db.commit()

    @staticmethod
    def _locked_roster(cursor, tribe):
        cursor.execute("SELECT roster FROM tribes WHERE id=%s FOR UPDATE", (tribe,))
        row = cursor.fetchone()
        if row is None:
            raise Conflict("unknown tribe")
        return json.loads(row[0])

    def commit(self, map_id, tribe, expected, roster, actor, event, rebase=False, local_id=None):
        roster, actor, event = clean_roster(roster), account(actor), str(uuid.UUID(event))
        with self.connect() as db, db.cursor() as cursor:
            old = self._locked_roster(cursor, tribe)
            cursor.execute("SELECT revision,tribe_id,map_id FROM roster_receipts WHERE event_id=%s", (event,))
            done = cursor.fetchone()
            if not done:
                cursor.execute("SELECT revision,tribe_id,map_id FROM tribe_events WHERE event_id=%s", (event,))
                done = cursor.fetchone()
            if done:
                if done[1:] != (tribe, map_id):
                    raise Conflict("event ID already used")
                return done[0]
            cursor.execute("SELECT revision FROM tribes WHERE id=%s", (tribe,))
            revision = cursor.fetchone()[0]
            cursor.execute("SELECT local_id FROM map_links WHERE map_id=%s AND tribe_id=%s",
                           (map_id, tribe))
            link = cursor.fetchone()
            if not link or link[0] is None or (local_id is not None and link[0] != local_id):
                raise Conflict("map binding changed")
            if revision != expected:
                if rebase is not True:
                    raise Conflict("roster revision changed")
                cursor.execute("SELECT roster FROM roster_versions WHERE tribe_id=%s AND revision=%s",
                               (tribe, expected))
                base = cursor.fetchone()
                if base is None:
                    raise Conflict("base roster revision unavailable")
                roster = merge_roster(json.loads(base[0]), old, roster)
            self.authorize(old, roster, actor)
            if roster == old:
                cursor.execute("INSERT INTO roster_receipts VALUES(%s,%s,%s,%s)", (event, tribe, map_id, revision))
                db.commit()
                return revision
            for eos in sorted(old["members"].keys() - roster["members"].keys()):
                cursor.execute("DELETE FROM tribe_members WHERE account_id=%s AND tribe_id=%s", (eos, tribe))
            for eos in sorted(roster["members"].keys() - old["members"].keys()):
                cursor.execute("INSERT INTO tribe_members VALUES(%s,%s)", (eos, tribe))
            cursor.execute("INSERT IGNORE INTO roster_versions VALUES(%s,%s,%s)", (tribe, revision, json.dumps(old)))
            cursor.execute("UPDATE tribes SET revision=%s,roster=%s WHERE id=%s",
                           (revision + 1, json.dumps(roster), tribe))
            cursor.execute("INSERT INTO roster_versions VALUES(%s,%s,%s)", (tribe, revision + 1, json.dumps(roster)))
            cursor.execute("INSERT INTO tribe_events(tribe_id,revision,actor,map_id,action,event_id) "
                           "VALUES(%s,%s,%s,%s,'roster',%s)", (tribe, revision + 1, actor, map_id, event))
            db.commit()
            return revision + 1

    @staticmethod
    def authorize(old, new, actor):
        before, after = old["members"], new["members"]
        if actor not in before:
            raise Conflict("acting player is not a member")
        role = before[actor]["role"]
        changed = {eos for eos in before.keys() | after.keys() if before.get(eos) != after.get(eos)}
        if any(before[eos]["survivor"] != after[eos]["survivor"]
               for eos in before.keys() & after.keys()):
            raise Conflict("survivor identity changed")
        if role == "owner":
            return
        if old["name"] != new["name"] or old["ranks"] != new["ranks"]:
            raise Conflict("owner permission required")
        if changed == {actor} and actor not in after:
            return
        if role != "admin" or any(
            before.get(eos, {}).get("role", "member") != "member"
            or after.get(eos, {}).get("role", "member") != "member" for eos in changed
        ):
            raise Conflict("tribe permission denied")
