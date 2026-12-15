#!/usr/bin/env python3
"""Independent verifier for shared_buffer CSV logs against course spec."""

import re
import sys
from collections import deque


EXPECTED_HEADER = ["seq", "event", "actor", "pid", "id", "type", "na", "nb", "value"]
STRICT_INT_RE = re.compile(r"^-?[0-9]+$")


def _parse_int_str(tok):
    """Parse an integer string safely, stripping redundant leading zeros."""
    sign = ""
    s = tok
    if s.startswith(("+", "-")):
        sign = s[0]
        s = s[1:]
    s = s.lstrip("0") or "0"
    return int(sign + s)


def parse_input(path):
    cfg = None
    tasks = {}
    producer_task_order = {}

    # Match C getline() line splitting on '\n' only
    with open(path, "r", encoding="utf-8", newline="\n") as f:
        for lineno, raw in enumerate(f, start=1):
            line = raw.strip()
            if not line:
                continue
            parts = line.split()
            cmd = parts[0]
            if cmd == "CONFIG":
                if cfg is not None:
                    raise ValueError(f"Line {lineno}: duplicate CONFIG")
                if len(parts) != 6:
                    raise ValueError(f"Line {lineno}: invalid CONFIG field count")
                cfg = {
                    "k": _parse_int_str(parts[1]),
                    "pa": _parse_int_str(parts[2]),
                    "pb": _parse_int_str(parts[3]),
                    "ca": _parse_int_str(parts[4]),
                    "cb": _parse_int_str(parts[5]),
                }
                if not (2 <= cfg["k"] <= 32):
                    raise ValueError(f"Line {lineno}: K out of range (2..32)")
                for role_key in ("pa", "pb", "ca", "cb"):
                    if not (1 <= cfg[role_key] <= 8):
                        raise ValueError(f"Line {lineno}: {role_key.upper()} out of range (1..8)")
            elif cmd == "DELAY":
                if cfg is None:
                    raise ValueError(f"Line {lineno}: DELAY before CONFIG")
                if len(parts) != 4:
                    raise ValueError(f"Line {lineno}: invalid DELAY field count")
                actor_tok = parts[1]
                if actor_tok not in expected_actors(cfg):
                    raise ValueError(f"Line {lineno}: invalid DELAY actor '{actor_tok}'")
                d1 = _parse_int_str(parts[2])
                d2 = _parse_int_str(parts[3])
                if not (0 <= d1 <= 3000 and 0 <= d2 <= 3000):
                    raise ValueError(f"Line {lineno}: DELAY out of range (0..3000)")
            elif cmd == "TASK":
                if cfg is None:
                    raise ValueError(f"Line {lineno}: TASK before CONFIG")
                if len(parts) != 5:
                    raise ValueError(f"Line {lineno}: invalid TASK field count")
                if len(tasks) >= 100:
                    raise ValueError(f"Line {lineno}: too many TASK entries (max 100)")
                tid = _parse_int_str(parts[1])
                if tid <= 0:
                    raise ValueError(f"Line {lineno}: TASK id must be positive")
                ttype = parts[2]
                if ttype not in ("A", "B"):
                    raise ValueError(f"Line {lineno}: invalid TASK type '{ttype}'")
                prod = _parse_int_str(parts[3])
                max_prod = cfg["pa"] if ttype == "A" else cfg["pb"]
                if not (1 <= prod <= max_prod):
                    raise ValueError(f"Line {lineno}: TASK producer out of range")
                val = _parse_int_str(parts[4])
                if not (-1000 <= val <= 1000):
                    raise ValueError(f"Line {lineno}: TASK value out of range (-1000..1000)")
                actor = f"P{ttype}{prod}"
                if tid in tasks:
                    raise ValueError(f"Line {lineno}: duplicate TASK id {tid}")
                tasks[tid] = {"id": tid, "type": ttype, "producer": actor, "value": val}
                producer_task_order.setdefault(actor, []).append(tid)
            else:
                raise ValueError(f"Line {lineno}: unknown directive '{cmd}'")

    if cfg is None:
        raise ValueError("Missing CONFIG in input file")
    return cfg, tasks, producer_task_order


def expected_actors(cfg):
    actors = set()
    for i in range(1, cfg["pa"] + 1):
        actors.add(f"PA{i}")
    for i in range(1, cfg["pb"] + 1):
        actors.add(f"PB{i}")
    for i in range(1, cfg["ca"] + 1):
        actors.add(f"CA{i}")
    for i in range(1, cfg["cb"] + 1):
        actors.add(f"CB{i}")
    return actors


def _try_strict_int(val, field, seq_or_line, errors):
    if not STRICT_INT_RE.match(val):
        errors.append(f"{seq_or_line}: invalid integer {field} '{val}'")
        return None
    try:
        return _parse_int_str(val)
    except ValueError as exc:
        errors.append(f"{seq_or_line}: integer {field} out of range: {exc}")
        return None


def verify(input_path, output_path):
    try:
        cfg, tasks, producer_task_order = parse_input(input_path)
    except (UnicodeDecodeError, OSError, ValueError) as exc:
        return [f"Invalid input file: {exc}"]

    k = cfg["k"]
    actors_expected = expected_actors(cfg)

    try:
        with open(output_path, "r", encoding="utf-8", newline="\n") as f:
            raw_text = f.read()
    except (UnicodeDecodeError, OSError) as exc:
        return [f"Cannot read CSV as UTF-8: {exc}"]

    if not raw_text:
        return ["Empty CSV file"]

    # Split strictly on '\n'; allow standard CRLF line endings while rejecting embedded control chars
    raw_lines = raw_text.split("\n")
    if raw_lines and raw_lines[-1] == "":
        raw_lines.pop()
    raw_lines = [line[:-1] if line.endswith("\r") else line for line in raw_lines]

    if not raw_lines:
        return ["Empty CSV file"]

    header_fields = raw_lines[0].split(",")
    if header_fields != EXPECTED_HEADER:
        return [f"Header mismatch: got {header_fields}, expected {EXPECTED_HEADER}"]

    errors = []
    events = []
    for lineno, raw_line in enumerate(raw_lines[1:], start=2):
        if '"' in raw_line or any(ord(ch) < 32 or ord(ch) == 127 for ch in raw_line):
            errors.append(f"Line {lineno}: illegal quote or control char in CSV line: {raw_line!r}")
            continue
        row = raw_line.split(",")
        if len(row) != 9:
            errors.append(f"Line {lineno}: expected 9 fields, got {len(row)}: {row}")
            continue
        seq = _try_strict_int(row[0], "seq", f"Line {lineno}", errors)
        pid = _try_strict_int(row[3], "pid", f"Line {lineno}", errors)
        if seq is None or pid is None:
            continue
        if seq <= 0 or pid <= 0:
            errors.append(f"Line {lineno}: seq and pid must be positive: {row}")
            continue
        events.append({
            "lineno": lineno,
            "seq": seq,
            "event": row[1],
            "actor": row[2],
            "pid": pid,
            "id": row[4],
            "type": row[5],
            "na": row[6],
            "nb": row[7],
            "value": row[8],
        })

    if errors:
        return errors

    # Verify seq is strictly 1..N with no duplicates or gaps
    seqs = [e["seq"] for e in events]
    if sorted(seqs) != list(range(1, len(events) + 1)):
        errors.append(f"seq is not a permutation of 1..{len(events)}")
        return errors

    # Sort by logical sequence number for state-machine replay
    events.sort(key=lambda e: e["seq"])

    actor_pid = {}
    pid_to_actor = {}
    reaped_actors = {}
    reaped_consumers_by_type = {"A": [], "B": []}
    consumer_got_sentinel = set()

    req_put_seen = {}        # tid -> (seq, actor, ttype)
    put_seen = {}
    get_seen = {}
    done_seen = {}
    sentinel_put = set()
    sentinel_get = set()

    pending_req_put = {}     # producer/PARENT actor -> (seq, tid, ttype)
    pending_req_get = {}     # consumer actor -> seq
    in_flight_work = {}      # consumer actor -> tid (between GET and DONE)
    producer_put_seq = {a: [] for a in producer_task_order}

    queue_a = deque()
    queue_b = deque()
    na = 0
    nb = 0

    for e in events:
        ev = e["event"]
        actor = e["actor"]
        pid = e["pid"]
        seq = e["seq"]
        loc = f"seq {seq}"

        if actor != "PARENT" and actor not in actors_expected:
            errors.append(f"{loc}: unknown actor '{actor}'")
            continue

        if actor in actor_pid and actor_pid[actor] != pid:
            errors.append(f"{loc}: actor {actor} changed PID ({actor_pid[actor]} -> {pid})")
        if pid in pid_to_actor and pid_to_actor[pid] != actor:
            errors.append(
                f"{loc}: PID {pid} shared by multiple actors ({pid_to_actor[pid]} and {actor})"
            )
        actor_pid[actor] = pid
        pid_to_actor[pid] = actor

        if actor in reaped_actors:
            errors.append(f"{loc}: actor {actor} emitted {ev} after REAP")

        if ev == "REQ_PUT":
            if not (actor == "PARENT" or actor.startswith("PA") or actor.startswith("PB")):
                errors.append(f"{loc}: REQ_PUT by non-producer {actor}")
            if e["na"] != "-" or e["nb"] != "-" or e["value"] != "-":
                errors.append(f"{loc}: REQ_PUT invalid '-' fields: {e}")
            tid = _try_strict_int(e["id"], "id", loc, errors)
            if tid is None:
                continue
            ttype = e["type"]
            if actor in pending_req_put:
                errors.append(
                    f"{loc}: producer {actor} issued duplicate REQ_PUT while task {pending_req_put[actor][1]} is pending"
                )
            if tid < 0:
                if ttype not in ("A", "B"):
                    errors.append(f"{loc}: REQ_PUT sentinel invalid type '{ttype}'")
                elif actor != "PARENT" and not actor.startswith("P" + ttype):
                    errors.append(f"{loc}: REQ_PUT sentinel {tid} by invalid actor {actor}")
                if tid in req_put_seen:
                    errors.append(f"{loc}: duplicate REQ_PUT for sentinel {tid}")
            elif tid not in tasks:
                errors.append(f"{loc}: REQ_PUT unknown task id {tid}")
            else:
                t = tasks[tid]
                if ttype != t["type"] or actor != t["producer"]:
                    errors.append(f"{loc}: REQ_PUT task {tid} mismatch actor/type")
                if tid in req_put_seen:
                    errors.append(f"{loc}: duplicate REQ_PUT for task {tid}")
            req_put_seen[tid] = (seq, actor, ttype)
            pending_req_put[actor] = (seq, tid, ttype)

        elif ev == "PUT":
            if e["value"] != "-":
                errors.append(f"{loc}: PUT value must be '-'")
            tid = _try_strict_int(e["id"], "id", loc, errors)
            rec_na = _try_strict_int(e["na"], "na", loc, errors)
            rec_nb = _try_strict_int(e["nb"], "nb", loc, errors)
            if tid is None or rec_na is None or rec_nb is None:
                continue
            ttype = e["type"]

            if ttype not in ("A", "B"):
                errors.append(f"{loc}: PUT invalid type '{ttype}'")
                continue

            if tid < 0:
                if not (actor == "PARENT" or actor.startswith("P" + ttype)):
                    errors.append(f"{loc}: sentinel PUT by invalid actor {actor}")
                if tid in sentinel_put:
                    errors.append(f"{loc}: duplicate sentinel PUT {tid}")
                # If a REQ_PUT was issued for this sentinel, actor/type must match;
                # and actor must not have an unrelated pending REQ_PUT.
                if tid in req_put_seen:
                    rseq, ractor, rtype = req_put_seen[tid]
                    if rseq >= seq or ractor != actor or rtype != ttype:
                        errors.append(f"{loc}: sentinel PUT {tid} mismatch prior REQ_PUT")
                    if actor not in pending_req_put or pending_req_put[actor][1] != tid:
                        errors.append(f"{loc}: sentinel PUT {tid} does not match pending REQ_PUT for {actor}")
                    else:
                        del pending_req_put[actor]
                elif actor in pending_req_put:
                    errors.append(
                        f"{loc}: actor {actor} PUT sentinel {tid} while task {pending_req_put[actor][1]} REQ_PUT is pending"
                    )
                sentinel_put.add(tid)
                put_seen[tid] = seq
            else:
                if tid not in tasks:
                    errors.append(f"{loc}: PUT unknown task id {tid}")
                    continue
                t = tasks[tid]
                if actor != t["producer"] or ttype != t["type"]:
                    errors.append(f"{loc}: PUT task {tid} wrong actor/type")
                if tid not in req_put_seen or req_put_seen[tid][0] >= seq:
                    errors.append(f"{loc}: PUT without prior REQ_PUT for task {tid}")
                if actor not in pending_req_put or pending_req_put[actor][1] != tid:
                    errors.append(f"{loc}: PUT task {tid} does not match pending REQ_PUT for {actor}")
                else:
                    del pending_req_put[actor]
                if tid in put_seen:
                    errors.append(f"{loc}: duplicate PUT for task {tid}")
                non_sentinel_reaped = [
                    c for c in reaped_consumers_by_type[ttype] if c not in consumer_got_sentinel
                ]
                total_consumers = cfg["ca"] if ttype == "A" else cfg["cb"]
                if non_sentinel_reaped or len(reaped_consumers_by_type[ttype]) >= total_consumers:
                    errors.append(
                        f"{loc}: normal {ttype} task {tid} was PUT after consumer(s) {reaped_consumers_by_type[ttype]} already REAPed"
                    )
                put_seen[tid] = seq
                producer_put_seq.setdefault(actor, []).append(tid)

            if ttype == "A":
                na += 1
                queue_a.append(tid)
            else:
                nb += 1
                queue_b.append(tid)

            if rec_na != na or rec_nb != nb:
                errors.append(
                    f"{loc}: PUT na/nb mismatch (got {rec_na},{rec_nb}; expected {na},{nb})"
                )
            if not (0 <= na <= k - 1 and 0 <= nb <= k - 1 and na + nb <= k):
                errors.append(
                    f"{loc}: capacity constraint violated (K={k}, na={na}, nb={nb})"
                )

        elif ev == "REQ_GET":
            if not (actor.startswith("CA") or actor.startswith("CB")):
                errors.append(f"{loc}: REQ_GET by non-consumer {actor}")
            if e["id"] != "-" or e["na"] != "-" or e["nb"] != "-" or e["value"] != "-":
                errors.append(f"{loc}: REQ_GET invalid '-' fields: {e}")
            expected_type = actor[1] if len(actor) >= 2 else ""
            if e["type"] != expected_type:
                errors.append(f"{loc}: REQ_GET type mismatch for {actor}")
            if actor in consumer_got_sentinel:
                errors.append(f"{loc}: consumer {actor} issued REQ_GET after consuming end sentinel")
            if actor in in_flight_work:
                errors.append(
                    f"{loc}: consumer {actor} issued REQ_GET before DONE for task {in_flight_work[actor]}"
                )
            if actor in pending_req_get:
                errors.append(
                    f"{loc}: consumer {actor} issued duplicate REQ_GET while seq {pending_req_get[actor]} is still pending"
                )
            pending_req_get[actor] = seq

        elif ev == "GET":
            if not (actor.startswith("CA") or actor.startswith("CB")):
                errors.append(f"{loc}: GET by non-consumer {actor}")
            if e["value"] != "-":
                errors.append(f"{loc}: GET value must be '-'")
            tid = _try_strict_int(e["id"], "id", loc, errors)
            rec_na = _try_strict_int(e["na"], "na", loc, errors)
            rec_nb = _try_strict_int(e["nb"], "nb", loc, errors)
            if tid is None or rec_na is None or rec_nb is None:
                continue
            ttype = e["type"]

            if actor in consumer_got_sentinel:
                errors.append(f"{loc}: consumer {actor} issued GET after consuming end sentinel")
            if actor in in_flight_work:
                errors.append(
                    f"{loc}: consumer {actor} issued GET before DONE for task {in_flight_work[actor]}"
                )
            if actor not in pending_req_get:
                errors.append(f"{loc}: GET by {actor} without matching prior REQ_GET")
            else:
                del pending_req_get[actor]

            if len(actor) < 2 or ttype != actor[1]:
                errors.append(f"{loc}: GET type {ttype} mismatch consumer {actor}")
            if tid not in put_seen or put_seen[tid] >= seq:
                errors.append(f"{loc}: GET before PUT for task {tid}")
            if tid in get_seen:
                errors.append(f"{loc}: duplicate GET for task {tid}")
            get_seen[tid] = (seq, actor)
            if tid < 0:
                sentinel_get.add(tid)
                consumer_got_sentinel.add(actor)
            else:
                in_flight_work[actor] = tid

            if ttype == "A":
                if not queue_a:
                    errors.append(f"{loc}: GET A on empty queue_a")
                else:
                    front = queue_a.popleft()
                    if front != tid:
                        errors.append(f"{loc}: FIFO violated for A (got {tid}, expected {front})")
                na -= 1
            elif ttype == "B":
                if not queue_b:
                    errors.append(f"{loc}: GET B on empty queue_b")
                else:
                    front = queue_b.popleft()
                    if front != tid:
                        errors.append(f"{loc}: FIFO violated for B (got {tid}, expected {front})")
                nb -= 1

            if rec_na != na or rec_nb != nb:
                errors.append(
                    f"{loc}: GET na/nb mismatch (got {rec_na},{rec_nb}; expected {na},{nb})"
                )
            if not (0 <= na <= k - 1 and 0 <= nb <= k - 1 and na + nb <= k):
                errors.append(
                    f"{loc}: capacity constraint violated after GET (K={k}, na={na}, nb={nb})"
                )

        elif ev == "DONE":
            if e["na"] != "-" or e["nb"] != "-":
                errors.append(f"{loc}: DONE na/nb must be '-'")
            tid = _try_strict_int(e["id"], "id", loc, errors)
            res = _try_strict_int(e["value"], "value", loc, errors)
            if tid is None or res is None:
                continue
            ttype = e["type"]

            if tid < 0:
                errors.append(f"{loc}: sentinel {tid} must not generate DONE")
                continue
            if tid not in tasks:
                errors.append(f"{loc}: DONE unknown task id {tid}")
                continue
            if tid not in get_seen:
                errors.append(f"{loc}: DONE before GET for task {tid}")
            else:
                get_seq, get_actor = get_seen[tid]
                if get_seq >= seq or get_actor != actor:
                    errors.append(f"{loc}: DONE actor/order mismatch for task {tid}")
            if in_flight_work.get(actor) != tid:
                errors.append(f"{loc}: DONE task {tid} does not match in-flight task for {actor}")
            else:
                del in_flight_work[actor]
            if tid in done_seen:
                errors.append(f"{loc}: duplicate DONE for task {tid}")
            done_seen[tid] = seq

            t = tasks[tid]
            if ttype != t["type"]:
                errors.append(f"{loc}: DONE type mismatch for task {tid}")
            expected_res = 2 * t["value"] + 1
            if res != expected_res:
                errors.append(
                    f"{loc}: DONE value mismatch for task {tid} (got {res}, expected {expected_res})"
                )

        elif ev == "REAP":
            if actor == "PARENT":
                errors.append(f"{loc}: PARENT must not be REAPed")
                continue
            if e["id"] != "-" or e["type"] != "-" or e["na"] != "-" or e["nb"] != "-":
                errors.append(f"{loc}: REAP invalid '-' fields: {e}")
            status = _try_strict_int(e["value"], "value", loc, errors)
            if status is None:
                continue
            if status != 0:
                errors.append(f"{loc}: REAP non-zero exit status {status} for {actor}")
            if actor in pending_req_put:
                errors.append(f"{loc}: producer {actor} REAPed with pending REQ_PUT")
            if actor in in_flight_work:
                errors.append(f"{loc}: consumer {actor} REAPed with unfinished task {in_flight_work[actor]}")
            if actor in reaped_actors:
                errors.append(f"{loc}: duplicate REAP for {actor}")
            reaped_actors[actor] = seq
            if actor.startswith("CA"):
                if actor not in consumer_got_sentinel and any(x > 0 for x in queue_a):
                    errors.append(f"{loc}: consumer {actor} REAPed while normal A task(s) still buffered")
                reaped_consumers_by_type["A"].append(actor)
            elif actor.startswith("CB"):
                if actor not in consumer_got_sentinel and any(x > 0 for x in queue_b):
                    errors.append(f"{loc}: consumer {actor} REAPed while normal B task(s) still buffered")
                reaped_consumers_by_type["B"].append(actor)

        else:
            errors.append(f"{loc}: unknown event '{ev}'")

    # Final completeness checks
    if pending_req_put:
        errors.append(f"Unmatched REQ_PUT remaining at end: {pending_req_put}")
    normal_put = {tid for tid in put_seen if tid > 0}
    normal_get = {tid for tid in get_seen if tid > 0}
    if normal_put != set(tasks.keys()):
        errors.append(f"PUT task set mismatch: missing {set(tasks.keys()) - normal_put}")
    if normal_get != set(tasks.keys()):
        errors.append(f"GET task set mismatch: missing {set(tasks.keys()) - normal_get}")
    if set(done_seen.keys()) != set(tasks.keys()):
        errors.append(f"DONE task set mismatch: missing {set(tasks.keys()) - set(done_seen.keys())}")
    if sentinel_put != sentinel_get:
        errors.append(f"Unconsumed sentinel(s): {sentinel_put - sentinel_get}")
    if na != 0 or nb != 0 or queue_a or queue_b:
        errors.append(f"Buffer not empty at end: na={na}, nb={nb}")
    if set(reaped_actors.keys()) != actors_expected:
        errors.append(f"REAP actor mismatch: missing {actors_expected - set(reaped_actors.keys())}")

    for prod, expected_order in producer_task_order.items():
        actual_order = producer_put_seq.get(prod, [])
        if actual_order != expected_order:
            errors.append(
                f"Producer {prod} order mismatch: got {actual_order}, expected {expected_order}"
            )

    return errors


def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <input.txt> <output.csv>", file=sys.stderr)
        sys.exit(2)
    errs = verify(sys.argv[1], sys.argv[2])
    if errs:
        for err in errs[:20]:
            print(f"FAIL: {err}", file=sys.stderr)
        sys.exit(1)
    print("PASS")


if __name__ == "__main__":
    main()
