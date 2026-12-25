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
            return [
                {"id": tribe, "revision": revision, "roster": json.loads(roster),
                 "local_id": local, "pending": bool(pending)}
                for tribe, revision, roster, local, pending in cursor.fetchall()
            ]

    def seed(self, map_id, local_id, roster):
        local_id, roster = native_id(local_id), clean_roster(roster)
        with self.connect() as db, db.cursor() as cursor:
            cursor.execute("INSERT INTO tribes(roster) VALUES(%s)", (json.dumps(roster),))
            tribe = cursor.lastrowid
            cursor.executemany("INSERT INTO tribe_members VALUES(%s,%s)",
                               [(eos, tribe) for eos in roster["members"]])
            cursor.execute("INSERT INTO map_links(map_id,tribe_id,local_id) VALUES(%s,%s,%s)",
                           (map_id, tribe, local_id))
            cursor.execute("INSERT INTO tribe_events(tribe_id,revision,actor,map_id,action,event_id) "
                           "VALUES(%s,1,'console',%s,'seed',%s)", (tribe, map_id, str(uuid.uuid4())))
            db.commit()
            return tribe

    def reserve(self, map_id, tribe, eos):
        token = str(uuid.uuid4())
        with self.connect() as db, db.cursor() as cursor:
            roster = self._locked_roster(cursor, tribe)
            if account(eos) not in roster["members"]:
                raise Conflict("player is not a member")
            cursor.execute("SELECT local_id,reservation FROM map_links WHERE map_id=%s AND tribe_id=%s",
                           (map_id, tribe))
            if cursor.fetchone():
                raise Conflict("map is already linked or awaiting review")
            cursor.execute("INSERT INTO map_links(map_id,tribe_id,reservation) VALUES(%s,%s,%s)",
                           (map_id, tribe, token))
            db.commit()
            return token

    def bind(self, map_id, tribe, local_id, token=None):
        local_id = native_id(local_id)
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
            cursor.execute(
                "INSERT INTO map_links(map_id,tribe_id,local_id) VALUES(%s,%s,%s) "
                "ON DUPLICATE KEY UPDATE local_id=VALUES(local_id),reservation=NULL",
                (map_id, tribe, local_id),
            )
            db.commit()

    @staticmethod
    def _locked_roster(cursor, tribe):
        cursor.execute("SELECT roster FROM tribes WHERE id=%s FOR UPDATE", (tribe,))
        row = cursor.fetchone()
        if row is None:
            raise Conflict("unknown tribe")
        return json.loads(row[0])

    def commit(self, map_id, tribe, expected, roster, actor, event):
        roster, actor, event = clean_roster(roster), account(actor), str(uuid.UUID(event))
        with self.connect() as db, db.cursor() as cursor:
            old = self._locked_roster(cursor, tribe)
            cursor.execute("SELECT revision,tribe_id,map_id FROM tribe_events WHERE event_id=%s", (event,))
            done = cursor.fetchone()
            if done:
                if done[1:] != (tribe, map_id):
                    raise Conflict("event ID already used")
                return done[0]
            cursor.execute("SELECT revision FROM tribes WHERE id=%s", (tribe,))
            revision = cursor.fetchone()[0]
            if revision != expected:
                raise Conflict("roster revision changed")
            cursor.execute("SELECT local_id FROM map_links WHERE map_id=%s AND tribe_id=%s",
                           (map_id, tribe))
            link = cursor.fetchone()
            if not link or link[0] is None:
                raise Conflict("map not linked")
            self.authorize(old, roster, actor)
            if roster == old:
                return revision
            for eos in sorted(old["members"].keys() - roster["members"].keys()):
                cursor.execute("DELETE FROM tribe_members WHERE account_id=%s AND tribe_id=%s", (eos, tribe))
            for eos in sorted(roster["members"].keys() - old["members"].keys()):
                cursor.execute("INSERT INTO tribe_members VALUES(%s,%s)", (eos, tribe))
            cursor.execute("UPDATE tribes SET revision=%s,roster=%s WHERE id=%s",
                           (revision + 1, json.dumps(roster), tribe))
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
