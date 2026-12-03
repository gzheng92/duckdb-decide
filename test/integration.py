"""Test the actual loadable extension using DuckDB CLI and a local HTTP mock."""
import json
import os
import pathlib
import shutil
import signal
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = pathlib.Path(__file__).resolve().parents[1]
EXT = ROOT / 'build/release/extension/decide/decide.duckdb_extension'
CLI = os.environ.get('DUCKDB_CLI') or shutil.which('duckdb') or str(ROOT / 'build/release/duckdb')
requests = []
clef_requests = []
jev_requests = []
attempts = 0
overloaded = 0
unavailable = 0
in_flight = 0
peak = 0
lock = threading.Lock()

class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def handle_one_request(self):
        try:
            super().handle_one_request()
        except (BrokenPipeError, ConnectionResetError):
            pass  # the client aborted the request, e.g. after another one failed

    def do_systemone(self, token, log, wrap):
        """System One format, shared by Cloudflare Clef (wrapped in a REST envelope) and TypeSafe Jev."""
        assert self.headers['Authorization'] == f'Bearer {token}', self.headers['Authorization']
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert set(body) == {'model', 'state', 'questions'}
        log.append(body)
        state = body['state']
        if state == 'unauthorized':
            self.send_response(401); self.end_headers(); return
        if state == 'invalid-question':
            self.send_response(422); self.send_header('x-typesafe-request-id', 'ts_req_42'); self.end_headers()
            self.wfile.write(json.dumps({'detail': [{'loc': ['body', 'questions'], 'msg': 'bad criteria'}]}).encode()); return
        evidence = None
        if state.startswith('{'):
            try:
                evidence = {row['id']: row['text'] for row in json.loads(state)['rows']}
            except (ValueError, KeyError, TypeError):
                pass
        answers = {}
        for name, q in body['questions'].items():
            record = evidence[name] if evidence else state
            n = int(record[4:]) if record.startswith('row ') else None
            if q['type'] == 'noul':
                answers[name] = {'type': 'noul', 'noul': (.9 if n % 2 == 0 else .1) if n is not None else .8}
            elif q['type'] == 'choice':
                options = list(q['criteria'])
                pick = 'unknown' if record == 'unknown' else options[n % len(options) if n is not None else 0]
                answers[name] = {'type': 'choice', 'choice': pick, 'probabilities': {o: 1 / len(options) for o in options}, 'confidence': .5}
            else:
                assert isinstance(q['criteria'], list)
                levels = len(q['criteria'])
                dist = {str(i): (1.0 if i == n % levels else 0.0) for i in range(levels)} if n is not None else {str(i): {1: .75, 2: .25}.get(i, 0.0) for i in range(levels)}
                answers[name] = {'type': 'score', 'score': n % levels if n is not None else 1.25, 'legend': {str(i): c for i, c in enumerate(q['criteria'])}, 'probabilities': dist, 'confidence': .5}
        model = 'jev-1.14.0' if body['model'] == 'jev-latest' else body['model']  # aliases resolve to versions
        reply = {'model': model, 'answers': answers, 'usage': {'input_tokens': 1, 'output_tokens': 0}}
        if state == 'extra-answer':
            reply['answers']['surprise'] = {'type': 'noul', 'noul': .5}
        self.send_response(200); self.end_headers()
        # Workers AI REST wraps output in a result envelope; its binding and Jev return it bare.
        self.wfile.write(json.dumps({'success': True, 'result': reply} if wrap and state != 'bare' else reply).encode())

    def do_POST(self):
        global attempts, overloaded, unavailable, in_flight, peak
        if self.path == '/clef':
            return self.do_systemone('cf-token', clef_requests, wrap=True)
        if self.path == '/v1/systemone':
            return self.do_systemone('jev-key', jev_requests, wrap=False)
        assert self.path == '/v1/decisions'
        assert self.headers['Authorization'] == 'Bearer mock-key'
        body = json.loads(self.rfile.read(int(self.headers['Content-Length'])))
        assert body['model'] == 'gpt-6-luna'
        requests.append(body)
        text = body['input']
        if text == 'retry':
            attempts += 1
            if attempts == 1:
                self.send_response(429); self.end_headers(); return
        if text == 'unauthorized':
            self.send_response(401); self.end_headers(); return
        if text.startswith('sleep '):  # 'sleep <seconds> <id>': a slow answer, counting overlap
            with lock:
                in_flight += 1; peak = max(peak, in_flight)
            try:
                time.sleep(float(text.split()[1]))
            finally:
                with lock:
                    in_flight -= 1
            text = 'yes'
        if text == 'overloaded':
            overloaded += 1
            if overloaded == 1:  # the first attempt is overloaded; the retry succeeds
                self.send_response(529); self.send_header('retry-after-ms', '1200'); self.end_headers(); return
        if text.startswith('slow-down'):  # trailing text keeps inputs distinct
            self.send_response(429); self.send_header('Retry-After', '120'); self.end_headers(); return
        if text == 'unavailable':
            unavailable += 1
            if unavailable == 1:
                self.send_response(503); self.end_headers(); return
        if text == 'no-quota':
            self.send_response(429); self.end_headers()
            self.wfile.write(json.dumps({'error': {'message': 'You exceeded your current quota', 'type': 'insufficient_quota', 'code': 'insufficient_quota'}}).encode()); return
        if text == 'busy':
            self.send_response(529); self.end_headers(); return
        if text.startswith('reject '):  # 'reject <id>': a 422 carrying request id req_<id>
            self.send_response(422); self.send_header('x-request-id', 'req_' + text[len('reject '):]); self.end_headers()
            self.wfile.write(json.dumps({'error': {'message': 'bad request'}}).encode()); return
        if text.startswith('slow-missing '):  # 'slow-missing <seconds> <id>': a slow 404, counting overlap
            with lock:
                in_flight += 1; peak = max(peak, in_flight)
            try:
                time.sleep(float(text.split()[1]))
            finally:
                with lock:
                    in_flight -= 1
            self.send_response(404); self.end_headers(); return
        if text.strip() == 'not-found':  # trailing spaces keep inputs distinct
            self.send_response(404); self.end_headers(); return
        if text == 'invalid-question':
            self.send_response(422); self.send_header('x-request-id', 'req_abc123'); self.end_headers()
            self.wfile.write(json.dumps({'error': {'message': 'questions[0].choices: bad\nvalue for mock-key'}}).encode()); return
        evidence = None
        if text.startswith('{'):
            try:
                evidence = {row['id']: row['text'] for row in json.loads(text)['rows']}
            except (ValueError, KeyError, TypeError):
                pass
        answers = []
        for q in body['questions']:
            record = evidence[q['name']] if evidence else text
            if evidence:
                assert len(evidence) == len(body['questions'])
                assert f"id is {q['name']}." in q['instructions']
            row_number = int(record[4:]) if record.startswith('row ') else None
            a = {'name': q.get('name'), 'type': q['type']}
            if record == 'refuse':
                a['type'] = 'refusal'
            elif q['type'] == 'predicate':
                a['probability'] = 2 if record == 'invalid' else (.9 if row_number % 2 == 0 else .1) if row_number is not None else .8
            elif q['type'] == 'choice':
                values = [c['value'] for c in q['choices']]
                a['choice'] = 'unknown' if record == 'unknown' else values[row_number % len(values) if row_number is not None else 0]
                rest = .3 / max(len(values) - 1, 1)
                a['probabilities'] = [{'value': v, 'probability': .7 if v == a['choice'] else rest} for v in values]
                a['confidence'] = .6
            elif q['type'] == 'score':
                levels = len(q['levels'])
                a['score'] = row_number % levels if row_number is not None else 1.25
                weights = {row_number % levels: 1.0} if row_number is not None else {1: .75, 2: .25}
                a['probabilities'] = [{'value': i, 'label': l['label'], 'probability': weights.get(i, 0.0)} for i, l in enumerate(q['levels'])]
                a['confidence'] = .4
            if record == 'no-dist':
                a.pop('probabilities', None); a.pop('confidence', None)
            if record == 'bad-sum' and 'probabilities' in a:
                a['probabilities'][0]['probability'] = 0.9
            if record == 'bad-keys' and 'probabilities' in a:
                a['probabilities'][0]['value'] = 'surprise'
            if record == 'bad-confidence' and 'confidence' in a:
                a['confidence'] = 1.5
            answers.append(a)
        if text == 'wrong-name':
            answers[0]['name'] = 'unexpected'
        self.send_response(200)
        if text == 'bad-sum':
            self.send_header('x-request-id', 'req_badsum')
        self.end_headers()
        self.wfile.write(json.dumps({'answers': answers, 'model': 'gpt-6-luna-2026-10-01'}).encode())

ThreadingHTTPServer.request_queue_size = 64  # the default of 5 drops bursts of concurrent connects
server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
threading.Thread(target=server.serve_forever, daemon=True).start()
setup = f"""LOAD '{EXT}';
SET decisions_endpoint='http://127.0.0.1:{server.server_port}/v1/decisions';
CREATE SECRET (TYPE decisions, API_KEY 'mock-key');
"""

clef_setup = f"""LOAD '{EXT}';
SET decisions_provider='cloudflare';
SET decisions_endpoint='http://127.0.0.1:{server.server_port}/clef';
CREATE SECRET (TYPE decisions, API_KEY 'cf-token', ACCOUNT_ID 'abc123');
"""

jev_setup = f"""LOAD '{EXT}';
SET decisions_provider='jev';
SET decisions_endpoint='http://127.0.0.1:{server.server_port}/v1/systemone';
CREATE SECRET (TYPE decisions, API_KEY 'jev-key');
"""

def run(sql, fail=None, prefix=setup, env=None, db=None):
    clean = {'OPENAI_API_KEY': '', 'CLOUDFLARE_API_TOKEN': '', 'CLOUDFLARE_ACCOUNT_ID': '', 'TYPESAFE_API_KEY': ''}
    p = subprocess.run([CLI] + ([db] if db else []) + ['-unsigned', '-json', '-c', prefix + sql], capture_output=True, text=True,
                       env={**os.environ, **clean, **(env or {})})
    if fail:
        assert p.returncode and fail in p.stderr, (sql, p.stderr)
        assert 'INTERNAL Error' not in p.stderr, (sql, p.stderr)
        return p.stderr
    assert p.returncode == 0, p.stderr
    output = p.stdout.strip()
    values = []
    decoder = json.JSONDecoder()
    while output:
        value, end = decoder.raw_decode(output)
        values.append(value)
        output = output[end:].lstrip()
    return values[-1]

def dry(sql, fail=None, prefix=setup, args='', **kw):
    quoted = sql.replace("'", "''")
    out = run(f"FROM decision_dry_run('{quoted}'{args})", fail=fail, prefix=prefix, **kw)
    # The CLI's JSON writes UBIGINT as a string; read the counts back as numbers.
    return out if fail else {k: int(v) if isinstance(v, str) and v.isdigit() else v for k, v in out[0].items()}

try:
    b1 = "SELECT * FROM (VALUES (true,0.9),(true,0.8),(false,0.7),(true,0.6),(false,0.4),(true,0.3),(false,0.2),(false,0.1)) t(l,p)"
    e = run(f"SELECT e.n::BIGINT AS n, e.positives::BIGINT AS positives, e.best_threshold, e.threshold, e.agreement, e.kappa, e.precision, e.recall, len(e.calibration) AS bins FROM (SELECT decision_eval_binary(l,p) AS e FROM ({b1}))")[0]
    assert e == {'n': 8, 'positives': 4, 'best_threshold': 0.5, 'threshold': 0.5, 'agreement': 0.75, 'kappa': 0.5, 'precision': 0.75, 'recall': 0.75, 'bins': 8}, e
    # Every cutoff in (0.1, 0.9] agrees fully; its midpoint 0.5 is used, not the observed 0.9.
    e = run("SELECT e.best_threshold AS t, e.agreement AS a FROM (SELECT decision_eval_binary(l,p) AS e FROM (VALUES (false,0.1),(true,0.9)) t(l,p))")[0]
    assert e == {'t': 0.5, 'a': 1.0}, e
    e = run(f"SELECT (decision_eval_binary(l,p,0.75)).recall AS r FROM ({b1})")[0]
    assert e['r'] == 0.5
    rows = run(f"SELECT v, (decision_eval_binary(l,p)).agreement AS a FROM (SELECT *, 'x' AS v FROM ({b1}) UNION ALL SELECT true, 0.9, 'y') GROUP BY v ORDER BY v")
    assert rows == [{'v': 'x', 'a': 0.75}, {'v': 'y', 'a': 1.0}]
    assert run("SELECT decision_eval_binary(l,p) IS NULL AS z FROM (VALUES (NULL::BOOLEAN, 0.5)) t(l,p)")[0]['z'] is True
    e = run("SELECT (decision_eval_binary(l,d)).kappa AS k FROM (VALUES (true,true),(false,false),(true,false),(false,false)) t(l,d)")[0]
    assert e['k'] == 0.5
    # Window use matches GROUP BY
    rows = run(f"SELECT DISTINCT v, (decision_eval_binary(l,p) OVER (PARTITION BY v)).agreement AS a FROM (SELECT *, 'x' AS v FROM ({b1}) UNION ALL SELECT true, 0.9, 'y') ORDER BY v")
    assert rows == [{'v': 'x', 'a': 0.75}, {'v': 'y', 'a': 1.0}], rows
    # A NULL-confidence row is skipped by the 4-argument choice form
    e = run("SELECT (decision_eval_choice(h,m,['a','b'],c)).n::BIGINT AS n FROM (VALUES ('a','a',0.9),('b','b',0.8),('b','a',NULL::DOUBLE)) t(h,m,c)")[0]
    assert e['n'] == 2, e
    # max_p = 1.0: best_threshold stays within [0, 1]; single-class human labels give NULL kappa
    e = run("SELECT (decision_eval_binary(l,p)).best_threshold AS t FROM (VALUES (false,1.0),(false,0.9),(true,0.2)) t(l,p)")[0]
    assert e['t'] <= 1 and e['t'] == 0.1, e  # midpoint of [0, 0.2]
    e = run("SELECT (decision_eval_binary(l,p,0.5)).kappa IS NULL AS z FROM (VALUES (true,0.2),(true,0.9),(true,0.6)) t(l,p)")[0]
    assert e['z'] is True, e
    # Review Focus 4: order and parallel combine must not matter
    a = run("SELECT decision_eval_binary(i % 3 = 0, (i % 97) / 96.0)::VARCHAR AS e FROM range(5000) t(i)")[0]
    b = run("SET threads=1; SELECT decision_eval_binary(i % 3 = 0, (i % 97) / 96.0)::VARCHAR AS e FROM (SELECT * FROM range(5000) t(i) ORDER BY hash(i))")[0]
    assert a == b
    c = run("SELECT (decision_eval_choice(h,m,['a','b','c'],c)).kappa AS k FROM (VALUES ('a','a',0.9),('a','b',0.2),('b','b',0.8),('b','b',0.5),('c','c',0.95),('c','a',0.1)) t(h,m,c)")[0]
    assert abs(c['k'] - 0.5) < 1e-9
    run("SELECT decision_eval_choice(h,m,['energy']) FROM (VALUES ('Energy ','energy')) t(h,m)", fail="Label 'Energy ' is not one of the labels")
    run("SELECT decision_eval_choice(h,m,l) FROM (VALUES ('a','a',['a'])) t(h,m,l)", fail='labels must be a constant')
    s = run("SELECT (decision_eval_score(h,s,['low','mid','high'])).weighted_kappa AS w FROM (VALUES ('low',0.2),('mid',1.5),('high',2.0),('high',0.9),('mid',0.5)) t(h,s)")[0]
    assert abs(s['w'] - 0.6428571428571428) < 1e-9
    run("SELECT decision_eval_score(h,s,['low','mid','high']) FROM (VALUES ('extreme',1.0)) t(h,s)", fail="Label 'extreme' is not one of the levels")
    run("SELECT decision_eval_binary(l,p,NULL) FROM (VALUES (true,0.5)) t(l,p)", fail='threshold must not be NULL')
    run("SELECT decision_eval_binary(l,p,1.5) FROM (VALUES (true,0.5)) t(l,p)", fail='Threshold must be between 0 and 1')
    run("SELECT decision_eval_binary(l,p,'NaN'::DOUBLE) FROM (VALUES (true,0.5)) t(l,p)", fail='Threshold must be between 0 and 1')
    run("SELECT decision_eval_binary(l,p) FROM (VALUES (true,'NaN'::DOUBLE),(false,0.2),(true,0.7)) t(l,p)", fail='Prediction must be between 0 and 1')
    run("SELECT decision_eval_choice(h,m,['a','b'],c) FROM (VALUES ('a','a','NaN'::DOUBLE),('b','a',0.2),('b','b',0.7)) t(h,m,c)", fail='Confidence must be between 0 and 1')
    run("SELECT decision_eval_score(h,s,['low','mid','high']) FROM (VALUES ('low','NaN'::DOUBLE),('mid',0.2),('high',1.7)) t(h,s)", fail='Score must be between 0 and 2')
    run("SELECT decision_eval_score(h,s,['only']) FROM (VALUES ('only','NaN'::DOUBLE),('only',0.2)) t(h,s)", fail='Levels must be nonempty, unique, and at least 2')
    run("SELECT decision_eval_choice(h,m,['a','a']) FROM (VALUES ('a','a')) t(h,m)", fail='Labels must be nonempty and unique')
    run("SELECT decision_eval_binary(l,p,p) FROM (VALUES (true,0.5)) t(l,p)", fail='threshold must be a constant')
    assert run("SELECT decision('yes','Is it true?') AS v")[0]['v'] is True
    assert run("SELECT decision('yes','Is it true?',.9) AS v")[0]['v'] is False
    assert run("SELECT decision_prob('yes','Is it true?') AS v")[0]['v'] == .8
    assert run("SELECT decision_choice('yes','Route?', ['billing','other']) AS v")[0]['v'] == 'billing'
    assert run("SELECT decision_score('yes','Severity?', ['low','medium','high']) AS v")[0]['v'] == 1.25
    assert run("SELECT decision_choice('yes','Route?', MAP {'billing':'Payments and refunds','other':NULL}) AS v")[0]['v'] == 'billing'
    assert requests[-1]['questions'][0]['choices'] == [{'value':'billing','description':'Payments and refunds'},{'value':'other','description':'other'}]
    assert run("SELECT decision_score('yes','Severity?', MAP {'low':'Cosmetic','mid':NULL,'high':'Blocks work'}) AS v")[0]['v'] == 1.25
    assert requests[-1]['questions'][0]['levels'] == [{'label':'low','description':'Cosmetic'},{'label':'mid','description':'mid'},{'label':'high','description':'Blocks work'}]
    d = run("SELECT r.choice, r.probabilities['a'] AS pa FROM (SELECT decision_choice_detail('yes','Q', MAP {'a':'A','b':'B'}) AS r)")[0]
    assert d == {'choice': 'a', 'pa': .7}  # probabilities stay keyed by label
    assert run("SELECT (decision_score_detail('yes','Q', MAP {'a':'A','b':'B','c':'C'})).score AS v")[0]['v'] == 1.25
    run("SELECT decision_choice('yes','Route?', ['billing','other'])")
    assert requests[-1]['questions'][0]['choices'] == [{'value':'billing','description':'billing'},{'value':'other','description':'other'}]
    before = len(requests)
    run("SET decisions_batch_size=1; SELECT decision_choice('yes','Q', CASE WHEN i=0 THEN MAP {'a':'X','b':'Y'} ELSE MAP {'a':'Z','b':'Y'} END) FROM range(2) t(i)")
    assert len(requests) == before + 2
    assert {r['questions'][0]['choices'][0]['description'] for r in requests[before:]} == {'X', 'Z'}
    before = len(requests)
    run("SELECT decision_choice('row ' || i,'Q', MAP {'a':'Alpha','b':'Beta'}) FROM range(4) t(i)")
    assert len(requests) == before + 1
    assert all(q['choices'][0]['description'] == 'Alpha' for q in requests[-1]['questions'])
    run("SELECT decision_choice('x','Q', MAP {'a':'','b':'B'})", fail='Descriptions must be nonempty strings')
    run("SELECT decision_choice('x','Q', MAP {'only':'One'})", fail='OpenAI Decisions needs at least 2 choices')
    before = len(requests)
    assert run("SELECT decision_choice('x','Q',NULL) AS v")[0]['v'] is None
    assert len(requests) == before
    assert run("SELECT decision_prob(p,'Relevant?') AS v FROM (SELECT 'patent' AS title) p")[0]['v'] == .8
    assert 'title' in requests[-1]['input']
    before = len(requests)
    assert run("SELECT decision_prob(NULL,'Q') AS v")[0]['v'] is None
    assert len(requests) == before
    rows = run("SELECT decision_prob('row ' || i,'Q') AS v FROM range(4) t(i)")
    assert [r['v'] for r in rows] == [.9, .1, .9, .1] and len(requests) == before + 1
    before = len(requests)
    rows = run("SELECT decision_prob('row ' || i,'Q') AS v FROM range(45) t(i)")
    assert [r['v'] for r in rows] == [.9 if i % 2 == 0 else .1 for i in range(45)]
    assert len(requests) == before + 3
    assert sorted(len(r['questions']) for r in requests[before:]) == sorted([20, 20, 5])
    before = len(requests)
    rows = run("SET decisions_batch_size=1; SELECT decision_prob('row ' || i,'Q') AS v FROM range(4) t(i)")
    assert len(requests) == before + 4 and [r['v'] for r in rows] == [.9, .1, .9, .1]
    before = len(requests)
    rows = run("SET decisions_batch_size=3; SELECT decision_prob(CASE WHEN i % 2=0 THEN NULL ELSE 'row ' || i END,'Q') AS v FROM range(11) t(i)")
    assert [r['v'] for r in rows] == [None if i % 2 == 0 else .1 for i in range(11)]
    assert len(requests) == before + 2
    rows = run("SELECT decision('row ' || i,'Q', CASE WHEN i % 2=0 THEN .95 ELSE .05 END) AS v FROM range(4) t(i)")
    assert [r['v'] for r in rows] == [False, True, False, True]
    before = len(requests)
    rows = run("SELECT decision_prob('row ' || i, 'Q' || i % 2) AS v FROM range(8) t(i)")
    assert [r['v'] for r in rows] == [.9 if i % 2 == 0 else .1 for i in range(8)]
    assert len(requests) == before + 2
    rows = run("SELECT decision_choice('row ' || i,'Q',['a','b']) AS v FROM range(6) t(i)")
    assert [r['v'] for r in rows] == ['a','b'] * 3
    rows = run("SELECT decision_score('row ' || i,'Q',['low','mid','high']) AS v FROM range(6) t(i)")
    assert [r['v'] for r in rows] == [0,1,2,0,1,2]
    before = len(requests)
    rows = run("SELECT decision_prob('row ' || i,'Q') AS v FROM range(2065) t(i)")
    assert [r['v'] for r in rows] == [.9 if i % 2 == 0 else .1 for i in range(2065)]
    assert len(requests) == before + 104  # 103 batches for 2048 rows, one for 17
    # Requests in a chunk run up to decisions_concurrency at a time; results keep row order.
    def slow(sql):
        global peak
        peak = 0
        started = time.monotonic()
        rows = run(sql)
        return rows, time.monotonic() - started
    before = len(requests)
    rows, took = slow("SET decisions_batch_size=1; SELECT i, decision_prob('sleep 0.6 ' || i,'Q') AS v FROM range(8) t(i)")
    assert [r['i'] for r in rows] == list(range(8)) and [r['v'] for r in rows] == [.8] * 8
    assert len(requests) == before + 8 and peak == 4 and took < 3.5  # default 4: two rounds, not eight
    rows, took = slow("SET decisions_batch_size=1; SET decisions_concurrency=8; SELECT decision_prob('sleep 0.6 ' || i,'Q') AS v FROM range(8) t(i)")
    assert peak == 8 and took < 2.5, (peak, took)
    rows, took = slow("SET decisions_batch_size=1; SET decisions_concurrency=1; SELECT decision_prob('sleep 0.2 ' || i,'Q') AS v FROM range(4) t(i)")
    assert peak == 1 and took >= .8
    questions_slow = json.dumps([{'type':'predicate','name':'one','instructions':'Q'}])
    rows, took = slow(f"SET decisions_concurrency=3; SELECT decision_answers('sleep 0.6 ' || i,'{questions_slow}') AS v FROM range(6) t(i)")
    assert len(rows) == 6 and peak == 3 and took < 3
    for size in [0, 33]:
        run(f"SET decisions_concurrency={size}; SELECT decision_prob('x','Q')", fail='between 1 and 32')
    # The first failure stops new requests and aborts slow ones already in flight.
    before = len(requests)
    started = time.monotonic()
    run("SET decisions_batch_size=1; SET decisions_concurrency=2; SELECT decision_prob(x,'Q') FROM (VALUES ('unauthorized'), ('sleep 5 a'), ('sleep 5 b'), ('sleep 5 c'), ('sleep 5 d')) t(x)", fail='HTTP 401')
    assert time.monotonic() - started < 4 and len(requests) - before <= 3
    # Identical (input, question) rows in a chunk are sent once and share the answer.
    before = len(requests)
    rows = run("SELECT decision_prob('row ' || (i % 3),'Q') AS v FROM range(12) t(i)")
    assert [r['v'] for r in rows] == [[.9, .1, .9][i % 3] for i in range(12)]
    assert len(requests) == before + 1 and len(requests[-1]['questions']) == 3
    before = len(requests)
    rows = run("SELECT decision_prob('same','Q') AS v FROM range(50)")
    assert [r['v'] for r in rows] == [.8] * 50 and len(requests) == before + 1
    assert 'rows' not in requests[-1]['input']  # one distinct row is sent unbatched
    before = len(requests)
    rows = run("SELECT decision('row 0','Q', CASE WHEN i % 2=0 THEN .95 ELSE .05 END) AS v FROM range(4) t(i)")
    assert [r['v'] for r in rows] == [False, True, False, True] and len(requests) == before + 1
    before = len(requests)
    rows = run("SELECT decision_prob('row 1','Q' || (i % 2)) AS v FROM range(6) t(i)")
    assert len(requests) == before + 2  # a different question is a different decision
    before = len(requests)
    rows = run("SELECT decision_choice('row 1','Q', CASE WHEN i < 4 THEN ['a','b'] ELSE ['a','b','c'] END) AS v FROM range(6) t(i)")
    assert [r['v'] for r in rows] == ['b'] * 6 and len(requests) == before + 2  # options are part of the question
    # Detail functions: confidence, per-option probabilities (scores keyed by level label), model.
    # The CI CLI is built without the json extension, so -json prints lists as plain text:
    # select scalars only (array_to_string for key order, element access for values).
    detail = run("SELECT d.choice, d.confidence, d.probabilities['a'] AS pa, d.probabilities['b'] AS pb, array_to_string(map_keys(d.probabilities), ',') AS k, d.model "
                 "FROM (SELECT decision_choice_detail('row 1','Q',['a','b']) AS d)")[0]
    assert detail == {'choice': 'b', 'confidence': .6, 'pa': .3, 'pb': .7, 'k': 'a,b', 'model': 'gpt-6-luna-2026-10-01'}, detail
    detail = run("SELECT d.score, d.confidence, array_to_string(map_keys(d.probabilities), ',') AS k, d.probabilities['low'] AS lo, d.probabilities['mid'] AS mid, d.probabilities['high'] AS hi "
                 "FROM (SELECT decision_score_detail('yes','Severity?',['low','mid','high']) AS d)")[0]
    assert detail == {'score': 1.25, 'confidence': .4, 'k': 'low,mid,high', 'lo': 0, 'mid': .75, 'hi': .25}, detail
    rows = run("SELECT (decision_choice_detail('row ' || i,'Q',['a','b','c'])).choice AS v FROM range(6) t(i)")
    assert [r['v'] for r in rows] == ['a', 'b', 'c'] * 2  # batched rows map back correctly
    detail = run("SELECT d.confidence IS NULL AS c, d.probabilities IS NULL AS p, d.choice FROM (SELECT decision_choice_detail('no-dist','Q',['a','b']) AS d)")[0]
    assert detail == {'c': True, 'p': True, 'choice': 'a'}
    assert run("SELECT decision_choice_detail(NULL,'Q',['a','b']) IS NULL AS v")[0]['v'] is True
    run("SELECT decision_choice_detail('bad-sum','Q',['a','b'])", fail='do not sum to 1')
    run("SELECT decision_score_detail('bad-keys','Q',['a','b','c'])", fail='Invalid probability distribution')
    run("SELECT decision_choice_detail('bad-confidence','Q',['a','b'])", fail='out of range')
    assert run("SELECT decision_choice('bad-sum','Q',['a','b']) AS v")[0]['v'] == 'a'  # plain functions ignore the distribution
    for size in [0,129]:
        before = len(requests)
        run(f"SET decisions_batch_size={size}; SELECT decision_prob('x','Q')", fail='between 1 and 128')
        assert len(requests) == before
    before = len(requests)
    run("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), ('refuse')) t(x)", fail='refused')
    assert len(requests) == before + 1
    before = len(requests)
    run("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), ('invalid')) t(x)", fail='out of range')
    assert len(requests) == before + 1
    before = len(requests)
    rows = run("SELECT decision_prob(repeat('x',3000000) || i,'Q') AS v FROM range(6) t(i)")
    assert len(rows) == 6 and len(requests) == before + 2
    before = len(requests)
    run("SELECT decision_prob(repeat('x',10000000),'Q')", fail='Request exceeds the 9 MiB request limit for OpenAI Decisions')
    assert len(requests) == before
    # OpenAI GA limits: 2-255 choices, up to 10 levels, 400 questions per request; nothing is sent.
    run("SELECT decision_choice('x','Q',['only'])", fail='OpenAI Decisions needs at least 2 choices')
    run("SELECT decision_score('x','Q',[i::VARCHAR FOR i IN range(11)])", fail='OpenAI Decisions accepts at most 10 score levels')
    many = json.dumps([{'type':'predicate','name':f'q{i}','instructions':'Q'} for i in range(401)])
    run(f"SELECT decision_answers('x','{many}')", fail='OpenAI Decisions accepts at most 400 questions per request')
    assert len(requests) == before
    # 503 (OpenAI's overloaded) is retried; a 429 for an exhausted quota is not.
    before = len(requests)
    assert run("SELECT decision_prob('unavailable','Q') AS v")[0]['v'] == .8 and len(requests) == before + 2
    before = len(requests)
    run("SELECT decision_prob('no-quota','Q')", fail='HTTP 429: You exceeded your current quota')
    assert len(requests) == before + 1
    assert run("SELECT decision_prob('retry','Q') AS v")[0]['v'] == .8 and attempts == 2
    # 529 is retried too, waiting at least as long as retry-after-ms asks.
    started, before = time.monotonic(), len(requests)
    assert run("SELECT decision_prob('overloaded','Q') AS v")[0]['v'] == .8
    assert len(requests) == before + 2 and time.monotonic() - started >= 1.2
    # A server-requested wait above the cap fails at once instead of stalling the query.
    started, before = time.monotonic(), len(requests)
    run("SELECT decision_prob('slow-down','Q')", fail='retry after 120 s')
    assert len(requests) == before + 1 and time.monotonic() - started < 10
    before = len(requests)
    run("SELECT decision_prob('busy','Q')", fail='HTTP 529')
    assert len(requests) == before + 3
    # Error bodies and request ids are shown; the API key is never echoed.
    run("SELECT decision_prob('invalid-question','Q')", fail='HTTP 422: questions[0].choices: bad value for [redacted] (request id req_abc123)')
    run("SELECT decision_prob('refuse','Q')", fail='refused')
    run("SELECT decision_prob('invalid','Q')", fail='out of range')
    run("SELECT decision_prob('wrong-name','Q')", fail='identity mismatch')
    run("SELECT decision_choice('unknown','Q',['a','b'])", fail='unknown choice')
    run("SELECT decision_choice('x','Q',['a','a'])", fail='unique')
    run("SELECT decision_choice('x','Q',['a',NULL])", fail='NULL option')
    run("SELECT decision('x','Q',2)", fail='Threshold')
    before = len(requests)
    run("SELECT decision_prob('unauthorized','Q')", fail='HTTP 401')
    assert len(requests) == before + 1
    run("SET enable_external_access=false; SELECT decision_prob('x','Q')", fail='external access')
    questions = json.dumps([{'type':'predicate','name':'one','instructions':'Q'}, {'type':'predicate','name':'two','instructions':'Q2'}])
    rows = run(f"SELECT decision_answers('x','{questions}') AS v")
    assert rows[0]['v'] == {'one': .8, 'two': .8, '_refused': []}, rows
    before = len(requests)
    rows = run(f"SELECT decision_answers('x','{questions}') AS v FROM range(5)")
    assert len(rows) == 5 and all(r['v'] == rows[0]['v'] for r in rows) and len(requests) == before + 1
    rows = run(f"SELECT decision_answers('refuse','{questions}') AS v")
    assert rows[0]['v'] == {'one': None, 'two': None, '_refused': ['one', 'two']}, rows
    run("SELECT decision_prob('x','Q')", prefix=f"LOAD '{EXT}';", fail='OPENAI_API_KEY')
    secret = run("SELECT secret_string FROM duckdb_secrets() WHERE type='decisions'")
    assert 'mock-key' not in secret[0]['secret_string']
    # Cloudflare Clef backend
    cf = lambda sql, **kw: run(sql, **{'prefix': clef_setup, **kw})
    assert cf("SELECT decision('yes','Is it true?') AS v")[0]['v'] is True
    assert cf("SELECT decision_prob('yes','Is it true?') AS v")[0]['v'] == .8
    assert cf("SELECT decision_prob('bare','Q') AS v")[0]['v'] == .8
    assert cf("SELECT decision_choice('yes','Route?', ['billing','other']) AS v")[0]['v'] == 'billing'
    assert cf("SELECT decision_score('yes','Severity?', ['low','medium','high']) AS v")[0]['v'] == 1.25
    assert clef_requests[-1]['questions']['decision']['criteria'] == ['low', 'medium', 'high']
    cf("SELECT decision_choice('yes','Q', MAP {'a':'Alpha','b':NULL})")
    assert clef_requests[-1]['questions']['decision']['criteria'] == {'a': 'Alpha', 'b': 'b'}
    cf("SELECT decision_score('yes','Q', MAP {'low':'Cosmetic','mid':'Workaround','high':'Blocked'})")
    assert clef_requests[-1]['questions']['decision']['criteria'] == ['Cosmetic', 'Workaround', 'Blocked']
    before = len(clef_requests)
    cf("SELECT decision_choice('x','Q', MAP {'a':'A'})", fail='Cloudflare Clef needs at least 2 choices')
    assert len(clef_requests) == before
    before = len(clef_requests)
    rows = cf("SELECT decision_prob('row ' || i,'Q') AS v FROM range(150) t(i)")
    assert [r['v'] for r in rows] == [.9 if i % 2 == 0 else .1 for i in range(150)]
    assert sorted(len(r['questions']) for r in clef_requests[before:]) == sorted([20] * 7 + [10])
    before = len(clef_requests)
    cf("SET decisions_batch_size=128; SELECT decision_prob('row ' || i,'Q') AS v FROM range(130) t(i)")
    assert sorted(len(r['questions']) for r in clef_requests[before:]) == sorted([64, 64, 2])
    rows = cf("SET decisions_model='clef-flash'; SELECT decision_prob('yes','Q') AS v")
    assert clef_requests[-1]['model'] == 'clef-flash'
    questions = json.dumps([{'type':'predicate','name':'one','instructions':'Q'},
                            {'type':'choice','name':'two','instructions':'Q2','choices':[{'value':'a','description':'A'},{'value':'b','description':'B'}]}])
    answers = cf(f"SELECT decision_answers('x','{questions}') AS v")[0]['v']
    assert answers == {'one': .8, 'two': 'a', '_refused': []}, answers
    assert clef_requests[-1]['questions']['two']['criteria'] == {'a': 'A', 'b': 'B'}
    bad = json.dumps([{'type':'predicate','name':'has space','instructions':'Q'}])
    cf(f"SELECT decision_answers('x','{bad}')", fail='may use only letters')
    cf("SELECT decision_choice('unknown','Q',['a','b'])", fail='unknown choice')
    cf("SELECT decision_prob('unauthorized','Q')", fail='Cloudflare Clef HTTP 401')
    detail = cf("SELECT d.choice, d.confidence, d.probabilities['a'] AS pa, d.probabilities['b'] AS pb, d.model FROM (SELECT decision_choice_detail('yes','Q',['a','b']) AS d)")[0]
    assert detail == {'choice': 'a', 'confidence': .5, 'pa': .5, 'pb': .5, 'model': 'clef'}, detail
    # Clef's own limits: 2-255 choices, 2-10 levels, 13 MiB bodies. Nothing is sent when one is broken.
    before = len(clef_requests)
    cf("SELECT decision_choice('x','Q',['a'])", fail='Cloudflare Clef needs at least 2 choices')
    cf("SELECT decision_score('x','Q',[i::VARCHAR FOR i IN range(11)])", fail='at most 10 score levels')
    cf("SELECT decision_choice('row ' || i,'Q', CASE WHEN i = 5 THEN ['a'] ELSE ['a','b'] END) FROM range(10) t(i)", fail='at least 2 choices')
    cf(f"SELECT decision_answers('x','{json.dumps([{'type':'choice','name':'c','instructions':'Q','choices':[{'value':'a'}]}])}')", fail='at least 2 choices')
    cf("SELECT decision_prob(repeat('x',14000000),'Q')", fail="the 13 MiB request limit for Cloudflare Clef")
    cf(f"SELECT decision_answers('x','{json.dumps([{'type':7,'name':'c','instructions':'Q'}])}')", fail='Unknown question type')
    assert len(clef_requests) == before
    rows = cf("SELECT decision_prob(repeat('x',3000000) || i,'Q') AS v FROM range(5) t(i)")
    assert len(rows) == 5 and len(clef_requests) == before + 2  # 15 MB splits under Clef's limit
    before = len(requests)
    run("SELECT decision_prob(repeat('x',3000000) || i,'Q') AS v FROM range(5) t(i)")
    assert len(requests) == before + 2  # OpenAI's 9 MiB cap splits them too
    cf("SELECT decision_prob('invalid-question','Q')", fail='Cloudflare Clef HTTP 422: [{"loc":["body","questions"],"msg":"bad criteria"}] (request id ts_req_42)')
    cf("SET decisions_model='gpt'; SELECT decision_prob('x','Q')", fail='clef-flash')
    cf("SELECT decision_prob('x','Q')", prefix=f"LOAD '{EXT}'; SET decisions_provider='cloudflare';", fail='CLOUDFLARE_API_TOKEN')
    cf("SELECT decision_prob('x','Q')", prefix=f"LOAD '{EXT}'; SET decisions_provider='cloudflare'; CREATE SECRET (TYPE decisions, API_KEY 'k');", fail='account_id')
    cf("SELECT decision_prob('x','Q')", prefix=clef_setup.replace('abc123', 'a/../b'), fail='Invalid account_id for Cloudflare Clef')
    cf("SET decisions_provider='other'; SELECT decision_prob('x','Q')", fail="Unknown decisions_provider 'other'; available: cloudflare, jev, openai")
    secret = cf("SELECT secret_string FROM duckdb_secrets() WHERE type='decisions'")
    assert 'cf-token' not in secret[0]['secret_string']
    # TypeSafe Jev: same System One format as Clef, from providers/jev.json alone
    jev = lambda sql, **kw: run(sql, **{'prefix': jev_setup, **kw})
    assert jev("SELECT decision('yes','Is it true?') AS v")[0]['v'] is True
    assert jev("SELECT decision_prob('yes','Is it true?') AS v")[0]['v'] == .8
    assert jev_requests[-1]['model'] == 'jev-latest' and jev_requests[-1]['questions']['decision']['type'] == 'noul'
    assert jev("SELECT decision_choice('yes','Route?', ['billing','other']) AS v")[0]['v'] == 'billing'
    assert jev_requests[-1]['questions']['decision']['criteria'] == {'billing': 'billing', 'other': 'other'}
    assert jev("SELECT decision_score('yes','Severity?', ['low','medium','high']) AS v")[0]['v'] == 1.25
    detail = jev("SELECT d.score, array_to_string(map_keys(d.probabilities), ',') AS k, d.probabilities['medium'] AS mid, d.probabilities['high'] AS hi, d.model FROM (SELECT decision_score_detail('yes','Severity?',['low','medium','high']) AS d)")[0]
    assert detail == {'score': 1.25, 'k': 'low,medium,high', 'mid': .75, 'hi': .25, 'model': 'jev-1.14.0'}, detail  # the resolved version
    before = len(jev_requests)
    rows = jev("SET decisions_batch_size=128; SELECT decision_prob('row ' || i,'Q') AS v FROM range(130) t(i)")
    assert [r['v'] for r in rows] == [.9 if i % 2 == 0 else .1 for i in range(130)]
    assert sorted(len(r['questions']) for r in jev_requests[before:]) == sorted([128, 2])  # no provider cap, unlike Clef
    jev("SET decisions_model='jev-1.14.0'; SELECT decision_prob('yes','Q') AS v")
    assert jev_requests[-1]['model'] == 'jev-1.14.0'
    spaced = json.dumps([{'type':'predicate','name':'has space','instructions':'Q'}])
    assert jev(f"SELECT (decision_answers('x','{spaced}')).\"has space\" AS v")[0]['v'] == .8
    jev("SELECT decision_choice('unknown','Q',['a','b'])", fail='unknown choice')
    proto = json.dumps([{'type':'predicate','name':'__proto__','instructions':'Q'}])
    jev(f"SELECT decision_answers('x','{proto}')", fail="'__proto__' is reserved")
    # Without a key nothing is sent; the error shows whether the endpoint itself was accepted.
    no_key = f"LOAD '{EXT}'; SET decisions_endpoint='%s'; "
    run("SELECT decision_prob('x','Q')", prefix=no_key % 'https://api.openai.com/v1/decisions', fail='set OPENAI_API_KEY')
    run("SELECT decision_prob('x','Q')", prefix=no_key % 'https://evil.example/v1', fail='loopback mock server')
    jev("SELECT decision_prob('extra-answer','Q')", fail='answer count mismatch')
    jev("SELECT decision_prob('unauthorized','Q')", fail='TypeSafe Jev HTTP 401')
    before = len(jev_requests)
    jev("SELECT decision_prob(repeat('x',18000000),'Q')", fail="extension's 16 MiB limit")  # Jev sets no smaller cap
    rows = jev("SELECT decision_prob(repeat('x',3000000) || i,'Q') AS v FROM range(5) t(i)")
    assert len(rows) == 5 and len(jev_requests) == before + 1  # 15 MB fits in one request
    before = len(jev_requests)
    assert jev("SELECT decision_choice('row 0','Q',['only']) AS v")[0]['v'] == 'only'  # Jev allows one choice
    jev("SELECT decision_choice('x','Q',[i::VARCHAR FOR i IN range(256)])", fail='TypeSafe Jev accepts at most 255 choices')
    jev("SELECT decision_score('x','Q',[i::VARCHAR FOR i IN range(11)])", fail='TypeSafe Jev accepts at most 10 score levels')
    assert len(jev_requests) == before + 1
    jev("SET decisions_model='../admin'; SELECT decision_prob('x','Q')", fail="Invalid decisions_model '../admin'")
    jev("SELECT decision_prob('x','Q')", prefix=f"LOAD '{EXT}'; SET decisions_provider='jev';", fail='TYPESAFE_API_KEY')
    env_only = jev_setup.replace("CREATE SECRET (TYPE decisions, API_KEY 'jev-key');", '')
    assert jev("SELECT decision_prob('yes','Q') AS v", prefix=env_only, env={'TYPESAFE_API_KEY': 'jev-key'})[0]['v'] == .8
    # A secret scoped to one provider is used for it instead of the all-provider secret.
    scoped = f"""LOAD '{EXT}';
CREATE SECRET all_providers (TYPE decisions, API_KEY 'mock-key');
CREATE SECRET only_jev (TYPE decisions, API_KEY 'jev-key', SCOPE 'decisions://jev');
"""
    assert run("SELECT decision_prob('yes','Q') AS v", prefix=scoped + setup.split('\n')[1] + '\n')[0]['v'] == .8
    assert run("SELECT decision_prob('yes','Q') AS v", prefix=scoped + "SET decisions_provider='jev';\n" + jev_setup.split('\n')[2] + '\n')[0]['v'] == .8
    providers = run("SELECT name, format, default_model, key_env, array_to_string(secret_keys, ',') AS secret_keys, max_questions::INTEGER AS max_questions FROM decision_providers() ORDER BY name")
    assert [(p['name'], p['format'], p['default_model'], p['max_questions']) for p in providers] == [
        ('cloudflare', 'systemone', 'clef', 64), ('jev', 'systemone', 'jev-latest', None), ('openai', 'openai', 'gpt-6-luna', 400)]
    assert providers[0]['secret_keys'] == 'api_key,account_id' and providers[1]['key_env'] == 'TYPESAFE_API_KEY'
    two = json.dumps([{'type':'predicate','name':'one','instructions':'Q'}, {'type':'predicate','name':'two','instructions':'Q2'}])
    parity = [
        (setup, requests, "SELECT decision_prob('row ' || i,'Q') AS v FROM range(45) t(i)"),
        (setup, requests, "SELECT decision_prob('row ' || i,'Q') AS v FROM range(2065) t(i)"),
        (setup, requests, "SELECT decision_prob('row ' || (i % 3),'Q') AS v FROM range(12) t(i)"),
        (setup, requests, "SET decisions_batch_size=3; SELECT decision_prob(CASE WHEN i % 2=0 THEN NULL ELSE 'row ' || i END,'Q') FROM range(11) t(i)"),
        (setup, requests, "SELECT decision_prob(repeat('x',3000000) || i,'Q') FROM range(6) t(i)"),
        (setup, requests, f"SELECT decision_answers('x','{two}') FROM range(5)"),
        (clef_setup, clef_requests, "SET decisions_batch_size=128; SELECT decision_prob('row ' || i,'Q') FROM range(130) t(i)"),
    ]
    def rows_in(body):
        """Rows one logged request carried: a batched request asks one question per row."""
        try:
            return len(body['questions']) if 'rows' in json.loads(body.get('input', body.get('state'))) else 1
        except (ValueError, TypeError):
            return 1
    for prefix, log, sql in parity:
        before = len(log); run(sql, prefix=prefix); sent = log[before:]
        *settings, select = sql.split('; ')
        before = len(log)
        d = dry(select, prefix=prefix + ''.join(s + ';\n' for s in settings))
        assert len(log) == before, sql  # a dry run sends nothing
        assert d['requests'] == len(sent), (sql, d)
        assert d['rows_sent'] == sum(rows_in(b) for b in sent), (sql, d)
    d = dry("SELECT decision_prob('row ' || (i % 3),'Q') AS v FROM range(12) t(i)")
    assert (d['calls'], d['rows_sent'], d['duplicates_merged'], d['requests']) == (12, 3, 9, 1), d
    assert (d['provider'], d['model']) == ('openai', 'gpt-6-luna')
    d = dry("SELECT decision_prob(CASE WHEN i % 2=0 THEN NULL ELSE 'row ' || i END,'Q') FROM range(11) t(i)", prefix=setup + 'SET decisions_batch_size=3;\n')
    assert (d['calls'], d['rows_sent'], d['requests']) == (5, 5, 2), d
    d = dry("SELECT decision_prob(repeat('x',3000000) || i,'Q') FROM range(6) t(i)")
    assert d['requests'] == 2 and 17 < d['mb_sent'] < 18 and 8 < d['largest_request_mb'] <= 9, d
    assert d['est_input_tokens'] == round(d['mb_sent'] * 1048576 / 4)
    # No key, no secret, external access off: still free and still works.
    bare = f"LOAD '{EXT}';\n"
    bare_endpoint = bare + "SET decisions_endpoint='%s';\n"
    assert dry("SELECT decision_prob('row ' || i,'Q') FROM range(45) t(i)", prefix=bare)['requests'] == 3
    assert dry("SELECT decision_prob('x','Q')", prefix=setup + 'SET enable_external_access=false;\n')['requests'] == 1
    # Only one SELECT is accepted, and nothing runs when it is refused.
    for bad in ["CREATE TABLE made AS SELECT decision_prob('x','Q')", "SELECT 1; SELECT 2", "SET decisions_batch_size=5", "PRAGMA version"]:
        dry(bad, fail='decision_dry_run accepts a single SELECT statement')
    with tempfile.TemporaryDirectory() as tmp:
        db = os.path.join(tmp, 'guard.duckdb')
        dry("CREATE TABLE made AS SELECT decision_prob('x','Q')", db=db, fail='decision_dry_run accepts a single SELECT statement')
        assert run("SELECT count(*) AS n FROM duckdb_tables() WHERE table_name='made'", db=db)[0]['n'] == 0
    # An error in the query points into the query, not at the caret under decision_dry_run(.
    err = dry("SELECT a FROM t WHERE nope = 1", prefix=setup + "CREATE TABLE t(a INT);\n", fail='nope')
    assert '^' not in err and 'location' not in err, err
    # The endpoint checks a real run makes before sending apply, without the key check.
    dry("SELECT decision_prob('x','Q')", prefix=bare_endpoint % 'https://evil.example/v1', fail='loopback mock server')
    dry("SELECT decision_prob('x','Q')", prefix=bare_endpoint % 'http://127.0.0.1:1@evil.example/v1', fail='Invalid endpoint authority')
    # Real-run errors before sending show up for free.
    dry("SELECT decision_choice('x','Q',['only'])", fail='OpenAI Decisions needs at least 2 choices')
    dry("SELECT decision_prob(repeat('x',10000000),'Q')", fail='Request exceeds the 9 MiB request limit for OpenAI Decisions')
    dry("SELECT decision_prob('x','Q')", prefix=clef_setup + "SET decisions_model='gpt';\n", fail='clef-flash')
    dry("SELECT decision_prob('x','Q')", prefix=bare + "SET decisions_provider='jev'; SET decisions_model='../admin';\n", fail="Invalid decisions_model '../admin'")
    # No decide calls: zeros, with provider and model filled.
    d = dry("SELECT 42 AS answer")
    assert (d['calls'], d['requests'], d['mb_sent'], d['provider']) == (0, 0, 0, 'openai'), d
    # Counting never leaks into the caller's session.
    before = len(requests)
    run("FROM decision_dry_run('SELECT decision_prob(''x'',''Q'')'); SELECT decision_prob('yes','Q') AS v")
    assert len(requests) == before + 1
    # Settings, search path and current schema follow the caller; temp tables do not.
    d = dry("SELECT decision_prob('row ' || i,'Q') FROM t", prefix=setup + "CREATE SCHEMA s; CREATE TABLE s.t AS SELECT range AS i FROM range(4); USE s; SET decisions_batch_size=1;\n")
    assert d['requests'] == 4, d
    dry("SELECT decision_prob('x','Q') FROM tmp", prefix=setup + "CREATE TEMP TABLE tmp AS SELECT 1;\n", fail='tmp')
    two_schemas = setup + "CREATE SCHEMA s1; CREATE SCHEMA s2; CREATE TABLE s2.t AS SELECT range AS i FROM range(100); CREATE TABLE main.t AS SELECT range AS i FROM range(3); SET search_path='s1,s2';\n"
    assert run("SELECT count(*) AS n FROM t", prefix=two_schemas)[0]['n'] == 100
    assert dry("SELECT decision_prob('row ' || i,'Q') FROM t", prefix=two_schemas)['calls'] == 100
    # Inside an open transaction only committed rows are seen, and nothing hangs.
    d = dry("SELECT decision_prob('row ' || i,'Q') FROM c", prefix=setup + "SET decisions_batch_size=1; CREATE TABLE c AS SELECT range AS i FROM range(4); BEGIN; INSERT INTO c SELECT range FROM range(4, 8);\n")
    assert d['calls'] == 4, d
    # Cost and time estimates.
    sql = "SELECT decision_prob('row ' || i,'Q') FROM range(2065) t(i)"
    # 2,065 rows come as chunks of 2,048 and 17 rows: 103 + 1 requests at batch size 20.
    d = dry(sql, prefix=setup + 'SET threads=1;\n')
    assert d['est_cost'] is None and d['est_minutes_low'] is None and d['est_minutes_high'] is None
    assert (d['rounds_best'], d['rounds_worst']) == (26, 27), d  # best = max(ceil(104/4), ceil(103/4)); worst = 26 + 1
    d = dry(sql, args=', price_per_million_tokens := 2.0, seconds_per_request := 3.0', prefix=setup + 'SET threads=1;\n')
    assert abs(d['est_cost'] - d['est_input_tokens'] / 1e6 * 2.0) < 1e-9
    assert abs(d['est_minutes_low'] - d['rounds_best'] * 3.0 / 60) < 1e-9 and abs(d['est_minutes_high'] - d['rounds_worst'] * 3.0 / 60) < 1e-9
    d = dry(sql, prefix=setup + 'SET threads=4; SET decisions_concurrency=8;\n')
    # 2,065 rows -> chunks of 2048 and 17 -> 103 + 1 requests; worst = ceil(103/8) + ceil(1/8) = 13 + 1
    assert d['rounds_worst'] == 14 and d['rounds_best'] == max(-(-104 // 32), 13) == 13, d
    assert dry("SELECT 1", args=', seconds_per_request := 2.0')['est_minutes_high'] == 0
    for bad in ['price_per_million_tokens := -1', 'seconds_per_request := -0.5', "price_per_million_tokens := 'nan'::DOUBLE", "seconds_per_request := 'inf'::DOUBLE"]:
        dry("SELECT 1", args=', ' + bad, fail='must be a finite number of zero or more')
    # exact: true only when every decide result feeds just the output columns.
    ex = lambda sql, **kw: dry(sql, **kw)['exact']
    src = " FROM (VALUES ('row 1'), ('row 2')) t(x)"
    assert ex("SELECT 42") is True
    assert ex("SELECT decision_prob(x,'Q') AS v" + src) is True
    assert ex("SELECT CAST(decision_prob(x,'Q') AS VARCHAR) AS a, CASE WHEN decision(x,'Q') THEN 1 ELSE 0 END AS b" + src) is True
    assert ex("SELECT x" + src + " WHERE decision(x,'Q')") is False
    assert ex("SELECT x" + src + " WHERE decision(x,'Q1') AND decision(x,'Q2')") is False
    assert ex("SELECT x" + src + " ORDER BY decision_prob(x,'Q') LIMIT 1") is False
    assert ex("SELECT decision_choice(x,'Q',['a','b']) AS c, count(*)" + src + " GROUP BY ALL") is False
    assert ex("SELECT decision_prob(decision_choice(x,'Q',['a','b']),'Q2')" + src) is False
    # Two decide calls under CASE, COALESCE, AND or OR: one can decide whether the other runs.
    assert ex("SELECT CASE WHEN decision(x,'Q') THEN decision_prob(x,'Q2') END" + src) is False
    assert ex("SELECT COALESCE(decision_prob(x,'Q1'), decision_prob(x,'Q2'))" + src) is False
    assert ex("SELECT decision(x,'Q1') AND decision(x,'Q2')" + src) is False
    # A decide result passed up from a lower projection still counts as a decide call.
    vals = " FROM (VALUES ('r1'),('r2')) t(x)"
    assert ex("WITH d AS (SELECT decision_choice(x,'Q',['a','b']) c" + vals + ") SELECT decision_prob(c,'Q2') FROM d") is False
    assert ex("SELECT decision_prob(c,'Q2') FROM (SELECT decision_choice(x,'Q',['a','b']) c" + vals + ") d") is False
    assert ex("WITH d AS (SELECT x, decision(x,'Q') a" + vals + ") SELECT CASE WHEN a THEN decision_prob(x,'Q2') END FROM d") is False
    assert ex("WITH d AS (SELECT decision_prob(x,'Q') v" + vals + ") SELECT v + 1 FROM d") is True
    # A list lambda runs a decide call per element, and list_filter keeps elements by a decide result.
    assert ex("SELECT list_transform(list_filter([x, x||'z'], lambda e: decision(e,'q')), lambda y: decision(y,'r'))" + src) is False
    assert ex("SELECT x" + src + " WHERE len(list_filter([x], lambda e: decision(e,'q'))) > 0") is False
    assert ex("SELECT list_transform([x, x||'z'], lambda e: decision(e,'q'))" + src) is True
    # Ctrl-C stops a dry run: its query runs on an internal connection, which must see the interrupt.
    p = subprocess.Popen([CLI, '-unsigned', '-c', setup + "FROM decision_dry_run('SELECT sum(a.range*b.range) FROM range(200000) a, range(200000) b');"],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(1.5)
    p.send_signal(signal.SIGINT)
    try:
        p.wait(timeout=5)
    except subprocess.TimeoutExpired:
        p.kill(); p.wait()
        raise AssertionError('decision_dry_run kept running after SIGINT')
    # decisions_on_error='null': a failed row is NULL and its reason goes to decision_errors().
    null = setup + "SET decisions_on_error='null';\n"
    def errors(sql, prefix=null):
        return run(sql + "; SELECT function, question, input, kind, message, request_id, rows::INTEGER AS rows FROM decision_errors() ORDER BY input", prefix=prefix)
    rows = run("SELECT i, decision_choice('row ' || i,'Q', CASE WHEN i = 1 THEN ['a','a'] ELSE ['a','b'] END) AS v FROM range(3) t(i) ORDER BY i", prefix=null)
    assert [r['v'] for r in rows] == ['a', None, 'a'], rows
    e = errors("SELECT decision_choice('row ' || i,'Q', CASE WHEN i = 1 THEN ['a','a'] ELSE ['a','b'] END) FROM range(3) t(i)")
    assert [(x['function'], x['input'], x['kind'], x['rows']) for x in e] == [('decision_choice', 'row 1', 'invalid', 1)] and 'unique' in e[0]['message'] and not e[0]['message'].startswith('Decisions')
    e = errors("SELECT decision('x','Q', 2) FROM range(3)")
    assert [(x['kind'], x['rows']) for x in e] == [('invalid', 3)] and 'Threshold' in e[0]['message']
    rows = run("SELECT decision_prob(x,'Q') AS v FROM (VALUES ('yes'), (repeat('x',10000000))) t(x)", prefix=null)
    assert sorted(r['v'] is None for r in rows) == [False, True]
    assert errors("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), (repeat('x',10000000))) t(x)")[0]['kind'] == 'too_large'
    before = len(requests)
    rows = run("SELECT x, decision_prob(x,'Q') AS v FROM (VALUES ('yes'), ('refuse')) t(x) ORDER BY x", prefix=null)
    assert [r['v'] for r in rows] == [None, .8] and len(requests) == before + 1
    e = errors("SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), ('refuse')) t(x)")
    assert [(x['input'], x['kind'], x['message']) for x in e] == [('refuse', 'refusal', 'OpenAI Decisions refused this decision')]
    assert run("SELECT decision_choice_detail('refuse','Q',['a','b']) IS NULL AS v", prefix=null)[0]['v'] is True
    # NULL arguments are not failures; two functions in one statement both record.
    e = errors("SELECT decision_prob(NULL,'Q'), decision_prob('refuse','Q1'), decision_score('x','Q2',['low']) ")
    assert sorted(x['kind'] for x in e) == ['invalid', 'refusal'], e
    # The log: replaced by the next statement that runs a decide function, kept when read, empty in a new session.
    log = "SELECT count(*)::INTEGER AS n FROM decision_errors()"
    assert run(f"SELECT decision_prob('refuse','Q'); {log}; {log}", prefix=null)[0]['n'] == 1
    assert run(f"SELECT decision_prob('refuse','Q'); SELECT decision_prob('yes','Q'); {log}", prefix=null)[0]['n'] == 0
    assert run(log, prefix=null)[0]['n'] == 0
    assert run(f"SELECT decision_prob('refuse','Q'); SELECT 1; {log}", prefix=null)[0]['n'] == 1
    for bad in ['skip', 'NULL', 'Fail', '']:  # rejected at SET, before any query runs
        run(f"SET decisions_on_error='{bad}'", fail="decisions_on_error must be 'fail' or 'null'")
    # A 'null'-mode statement whose rows are all NULL still replaces the log.
    assert run(f"SELECT decision_prob('refuse','Q'); SELECT decision_prob(x,'Q') FROM (VALUES (NULL::VARCHAR)) t(x); {log}", prefix=null)[0]['n'] == 0
    # One bad answer fails its whole batch; other batches keep their answers.
    q = "SELECT i, decision_prob(CASE WHEN i = 7 THEN 'invalid' ELSE 'row ' || i END,'Q') AS v FROM range(45) t(i) ORDER BY i"
    rows = run(q, prefix=null)
    assert [r['v'] is None for r in rows] == [i < 20 for i in range(45)] and rows[20]['v'] == .9
    e = errors(q.replace(' ORDER BY i', ''))
    assert len(e) == 20 and {x['kind'] for x in e} == {'bad_answer'} and all('out of range' in x['message'] for x in e)
    # rejected carries the request id; network after retries; a failure does not cancel siblings.
    e = errors("SET decisions_batch_size=1; SELECT decision_prob(x,'Q') FROM (VALUES ('reject 1'), ('slow-down')) t(x)")
    assert sorted((x['kind'], x['request_id'] or '') for x in e) == [('network', ''), ('rejected', 'req_1')], e
    before = len(requests)
    rows = run("SET decisions_batch_size=1; SET decisions_concurrency=2; SELECT decision_prob(x,'Q') AS v FROM (VALUES ('reject 1'), ('sleep 0.5 a'), ('sleep 0.5 b')) t(x)", prefix=null)
    assert len(requests) == before + 3 and sorted(r['v'] for r in rows if r['v'] is not None) == [.8, .8]
    # decision_answers: NULL plus a record holding the question list.
    e = errors(f"SELECT decision_answers('reject 2','{two}')")
    assert e[0]['function'] == 'decision_answers' and e[0]['question'] == two and e[0]['kind'] == 'rejected'
    # Malformed detail probabilities or confidence fail their request as bad_answer; a sibling request keeps its answer.
    for call, bad, text in [("decision_choice_detail(x,'Q',['a','b'])", 'bad-sum', 'do not sum to 1'),
                            ("decision_score_detail(x,'Q',['a','b','c'])", 'bad-keys', 'Invalid probability distribution'),
                            ("decision_choice_detail(x,'Q',['a','b'])", 'bad-confidence', 'out of range')]:
        q = f"SET decisions_batch_size=1; SELECT x, {call} IS NULL AS v FROM (VALUES ('yes'), ('{bad}')) t(x) ORDER BY x"
        assert [(r['x'], r['v']) for r in run(q, prefix=null)] == [(bad, True), ('yes', False)], bad
        e = errors(q.replace(' ORDER BY x', ''))
        assert [(x['input'], x['kind']) for x in e] == [(bad, 'bad_answer')] and text in e[0]['message'], e
        assert e[0]['request_id'] == ('req_badsum' if bad == 'bad-sum' else None), e  # the mock sends an id for bad-sum only
    # Still fatal in 'null' mode.
    run("SET decisions_batch_size=1; SELECT decision_prob(x,'Q') FROM (VALUES ('yes'), ('unauthorized')) t(x)", prefix=null, fail='HTTP 401')
    run("SELECT decision_prob('no-quota','Q')", prefix=null, fail='exceeded your current quota')
    run("SET decisions_provider='nope'; SELECT decision_prob('x','Q')", prefix=null, fail='Unknown decisions_provider')
    # The cutoff: exactly 10 sent at concurrency 1; earlier answers kept; the rest not_sent.
    cut = "SET decisions_batch_size=1; SET decisions_concurrency=1; "
    before = len(requests)
    rows = run(cut + "SELECT i, decision_prob(CASE WHEN i = 0 THEN 'yes' ELSE 'reject ' || i END,'Q') AS v FROM range(16) t(i) ORDER BY i", prefix=null)
    assert len(requests) == before + 11 and rows[0]['v'] == .8 and all(r['v'] is None for r in rows[1:])
    e = errors(cut + "SELECT decision_prob(CASE WHEN i = 0 THEN 'yes' ELSE 'reject ' || i END,'Q') FROM range(16) t(i)")
    assert sorted(x['kind'] for x in e) == ['not_sent'] * 5 + ['rejected'] * 10
    assert all(x['message'].startswith('Not sent: 10 requests in a row failed; last failure: OpenAI Decisions HTTP 422') for x in e if x['kind'] == 'not_sent')
    # A success resets the count.
    before = len(requests)
    run(cut + "SELECT decision_prob(CASE WHEN i = 9 THEN 'yes' ELSE 'reject ' || i END,'Q') FROM range(19) t(i)", prefix=null)
    assert len(requests) == before + 19
    # 404 for every request trips it too; at default concurrency at most 13 are sent.
    before = len(requests)
    run("SET decisions_batch_size=1; SELECT decision_prob('not-found' || repeat(' ', i),'Q') FROM range(40) t(i)", prefix=null)
    assert 10 <= len(requests) - before <= 13
    # network failures trip the cutoff too: exactly 10 sent at concurrency 1.
    before = len(requests)
    e = run(cut + "SELECT decision_prob('slow-down ' || i,'Q') FROM range(15) t(i); SELECT kind, count(*)::INTEGER AS n FROM decision_errors() GROUP BY kind ORDER BY kind", prefix=null)
    assert len(requests) == before + 10 and [(x['kind'], x['n']) for x in e] == [('network', 10), ('not_sent', 5)], e
    # With several threads each runs its own chunk, so at most 10 + concurrency x threads - 1 are sent.
    peak, before = 0, len(requests)
    # Small row groups (a file database's option) let the four threads scan the table in parallel.
    with tempfile.TemporaryDirectory() as tmp:
        small = os.path.join(tmp, 'small.duckdb')
        run(f"ATTACH '{small}' AS small (ROW_GROUP_SIZE 2048); CREATE TABLE small.t AS SELECT range AS i FROM range(20000); "
            "SET threads=4; SET decisions_batch_size=1; SET decisions_concurrency=1; SELECT decision_prob('slow-missing 0.3 ' || i,'Q') FROM small.t", prefix=null)
    assert peak > 1 and 10 <= len(requests) - before <= 10 + 1 * 4 - 1, (peak, len(requests) - before)
    # too_large rows are not sent, so they do not count toward the cutoff.
    before = len(requests)
    rows = run(cut + f"SELECT i, decision_answers(CASE WHEN i < 11 THEN repeat('x',10000000) || i ELSE 'yes' END,'{two}') AS v FROM range(12) t(i) ORDER BY i; "
               "SELECT kind, count(*)::INTEGER AS n FROM decision_errors() GROUP BY kind ORDER BY kind", prefix=null)
    assert rows == [{'kind': 'too_large', 'n': 11}] and len(requests) == before + 1, rows
    # Repeated decision_answers inputs share one request and one record.
    e = errors(f"SELECT decision_answers('reject 3','{two}') FROM range(3)")
    assert [(x['kind'], x['rows'], x['request_id']) for x in e] == [('rejected', 3, 'req_3')], e
    # Typed decision_answers: one field per question, then _refused
    mixed = json.dumps([{'type':'predicate','name':'damaged','instructions':'Q'},
                        {'type':'choice','name':'route','instructions':'Q2','choices':[{'value':'support'},{'value':'billing'}]},
                        {'type':'score','name':'urgency','instructions':'Q3','levels':[{'label':'low'},{'label':'mid'},{'label':'high'}]}])
    r = run(f"SELECT decision_answers('x','{mixed}') AS v")[0]['v']
    assert r == {'damaged': 0.8, 'route': 'support', 'urgency': 1.25, '_refused': []}, r
    t = run(f"SELECT typeof(decision_answers('x','{mixed}')) AS t")[0]['t']
    assert t == 'STRUCT(damaged DOUBLE, route VARCHAR, urgency DOUBLE, _refused VARCHAR[])', t
    # Join on a field
    assert run(f"SELECT count(*) AS n FROM (VALUES ('support')) t(team) JOIN (SELECT decision_answers('x','{mixed}') AS r) ON t.team = r.route")[0]['n'] == 1
    # Refusal: NULL fields, names in _refused; copies agree (Review Focus 4)
    rows = run(f"SELECT decision_answers('refuse','{mixed}') AS v FROM range(3)")
    assert all(r['v'] == {'damaged': None, 'route': None, 'urgency': None, '_refused': ['damaged', 'route', 'urgency']} for r in rows), rows
    # NULL input
    assert run(f"SELECT decision_answers(NULL,'{mixed}') IS NULL AS z")[0]['z'] is True
    # Constant-list rule, NULL list, prepared statements (Review Focus 1)
    run(f"SELECT decision_answers('x', q) FROM (VALUES ('{mixed}')) t(q)", fail='decision_answers needs a constant question list, because each question becomes a field of the result')
    run("SELECT decision_answers('x', NULL)", fail='decision_answers needs a question list, not NULL')
    run("PREPARE p AS SELECT decision_answers('x', ?); EXECUTE p('[]')", fail='needs a constant question list')
    # Names
    run("SELECT decision_answers('x','[{\"type\":\"predicate\",\"instructions\":\"Q\"}]')", fail='Every question needs a name')
    run("SELECT decision_answers('x','[{\"type\":\"predicate\",\"name\":\"Route\",\"instructions\":\"Q\"},{\"type\":\"predicate\",\"name\":\"route\",\"instructions\":\"Q\"}]')",
        fail="Question names must be unique ignoring case: 'Route' and 'route'")
    for reserved in ('_refused', '_model'):
        run(f"SELECT decision_answers('x','[{{\"type\":\"predicate\",\"name\":\"{reserved}\",\"instructions\":\"Q\"}}]')", fail=f"Question name '{reserved}' is reserved")
    # A bad list fails before sending, in 'null' mode too
    before = len(requests)
    run("SELECT decision_answers('x','[{\"type\":\"bogus\",\"name\":\"a\",\"instructions\":\"Q\"}]')", prefix=null, fail='Unknown question type')
    assert len(requests) == before
    # Choices and levels are checked at bind: nothing is sent, in 'null' mode too
    def choice(choices, **extra):
        return json.dumps([{'type':'choice','name':'route','instructions':'Q','choices':choices, **extra}])
    def score(levels):
        return json.dumps([{'type':'score','name':'urgency','instructions':'Q','levels':levels}])
    need_value = 'Question \'route\': each choice needs a nonempty string "value"'
    need_label = 'Question \'urgency\': each level needs a nonempty string "label"'
    for bad, text in [(choice(['a', 'b']), need_value),
                      (choice([{'value': 1}, {'value': 'b'}]), need_value),
                      (choice([{'value': 'a'}, {'value': ''}]), need_value),
                      (choice([{'value': 'a'}, {'value': 'a'}]), "Question 'route': choice values must be unique: 'a'"),
                      (choice([{'value': 'a', 'description': 5}, {'value': 'b'}]), "Question 'route': a description must be a string"),
                      (score([{}, {}]), need_label),
                      (score([{'label': 'low'}, {'label': 'low'}]), "Question 'urgency': level labels must be unique: 'low'"),
                      (score([{'label': 'low', 'description': ['x']}, {'label': 'high'}]), "Question 'urgency': a description must be a string")]:
        for fn in ('decision_answers', 'decision_answers_detail'):
            for prefix in (setup, null):
                before = len(requests)
                run(f"SELECT {fn}('x','{bad}')", prefix=prefix, fail=text)
                assert len(requests) == before, (bad, fn)
    ok = choice([{'value': 'support', 'description': None}, {'value': 'billing', 'description': 'Money'}])
    assert run(f"SELECT decision_answers('x','{ok}').route AS v")[0]['v'] == 'support'
    run("SELECT decision_answers('x','[{\"type\":\"predicate\",\"name\":7,\"instructions\":\"Q\"}]')", fail='Every question needs a string name')
    # Quoted names (Review Focus 3), read from one call as the README advises
    odd = json.dumps([{'type':'predicate','name':'has space','instructions':'Q'}, {'type':'predicate','name':'select','instructions':'Q'}])
    r = run(f"SELECT r.\"has space\" AS a, r.\"select\" AS b FROM (SELECT decision_answers('x','{odd}') AS r)")[0]
    assert r == {'a': 0.8, 'b': 0.8}, r
    # Two calls with different lists in one SELECT keep their own types (Review Focus 2)
    r = run(f"SELECT decision_answers('x','{mixed}') AS a, decision_answers('x','{two}') AS b")[0]
    assert set(r['a']) == {'damaged', 'route', 'urgency', '_refused'} and set(r['b']) == {'one', 'two', '_refused'}, r
    # Dry run (Review Focus 5)
    dry(f"SELECT decision_answers('x', q) FROM (VALUES ('{two}')) t(q)", fail='needs a constant question list')
    assert dry(f"SELECT decision_answers('row ' || i,'{two}') FROM range(5) t(i)")['calls'] == 5
    # decision_answers_detail: per-question STRUCTs, then _model
    d = run(f"SELECT decision_answers_detail('x','{mixed}') AS v")[0]['v']
    assert d['damaged'] == {'probability': 0.8, 'refused': False}, d
    assert d['route'] == {'choice': 'support', 'confidence': 0.6, 'probabilities': {'support': 0.7, 'billing': 0.3}, 'refused': False}, d
    assert d['urgency']['score'] == 1.25 and d['urgency']['refused'] is False and list(d['urgency']['probabilities']) == ['low', 'mid', 'high'], d
    assert d['_model'] == 'gpt-6-luna-2026-10-01', d
    t = run(f"SELECT typeof(decision_answers_detail('x','{mixed}')) AS t")[0]['t']
    assert t.startswith('STRUCT(damaged STRUCT(probability DOUBLE, refused BOOLEAN), route STRUCT(choice VARCHAR, confidence DOUBLE, probabilities MAP(VARCHAR, DOUBLE), refused BOOLEAN)') and t.endswith('_model VARCHAR)'), t
    d = run(f"SELECT decision_answers_detail('refuse','{mixed}') AS v")[0]['v']
    assert d['route'] == {'choice': None, 'confidence': None, 'probabilities': None, 'refused': True}, d
    assert d['damaged'] == {'probability': None, 'refused': True}, d
    assert d['urgency'] == {'score': None, 'confidence': None, 'probabilities': None, 'refused': True}, d
    run(f"SELECT decision_answers_detail('x', q) FROM (VALUES ('{mixed}')) t(q)", fail='decision_answers_detail needs a constant question list')
    # An invalid distribution is a bad answer for the request
    e = errors(f"SELECT decision_answers_detail('bad-sum','{mixed}')")
    assert e[0]['function'] == 'decision_answers_detail' and e[0]['kind'] == 'bad_answer' and e[0]['request_id'] == 'req_badsum', e
    assert dry(f"SELECT decision_answers_detail('row ' || i,'{two}') FROM range(5) t(i)")['calls'] == 5
    # 'null' mode: a failed request gives a NULL STRUCT and one record
    rows = run(f"SELECT decision_answers('reject 2','{two}') IS NULL AS z", prefix=null)
    assert rows[0]['z'] is True
    for fn in ('decision_answers', 'decision_answers_detail'):
        e = errors(f"SELECT {fn}('reject 2','{two}') IS NULL AS z")
        assert len(e) == 1 and e[0]['function'] == fn and e[0]['question'] == two, e
    assert run(f"SELECT decision_answers_detail('reject 2','{two}') IS NULL AS z", prefix=null)[0]['z'] is True
    # Bind needs no key and no external access
    assert dry(f"SELECT decision_answers('row ' || i,'{two}') FROM range(5) t(i)", prefix=bare)['calls'] == 5
    run(f"SET enable_external_access=false; PREPARE p AS SELECT decision_answers('x', '{two}'); SELECT 1 AS ok")
    # Dry run in 'null' mode counts rows that fail before sending; the caller's log is untouched.
    d = dry("SELECT decision_choice('row ' || i,'Q', CASE WHEN i = 1 THEN ['a','a'] ELSE ['a','b'] END) FROM range(3) t(i)", prefix=null)
    assert (d['calls'], d['rows_failing'], d['rows_sent'], d['duplicates_merged'], d['requests']) == (3, 1, 2, 0, 1), d
    assert dry("SELECT decision_prob('x','Q')")['rows_failing'] == 0
    dry("SELECT decision_choice('x','Q',['a','a'])", fail='unique')  # 'fail' mode still errors
    d = dry("SELECT decision_choice('x','Q',['a','a']) FROM range(4)", prefix=null)
    assert (d['calls'], d['rows_failing'], d['rows_sent'], d['duplicates_merged'], d['requests']) == (4, 4, 0, 0, 0), d
    d = dry("SELECT decision_prob(x,'Q') FROM (VALUES ('a'), ('a'), (repeat('x',10000000))) t(x)", prefix=null)
    assert (d['calls'], d['rows_failing'], d['rows_sent'], d['duplicates_merged']) == (3, 1, 1, 1), d
    log = "SELECT count(*)::INTEGER AS n FROM decision_errors()"
    assert run(f"SELECT decision_prob('refuse','Q'); FROM decision_dry_run('SELECT decision(''x'',''Q'',2)'); {log}", prefix=null)[0]['n'] == 1
    run("SELECT decision_prob('refuse','Q')", fail='refused')  # 'fail' stays the default
    print('Passed SQL/HTTP integration checks, including batching, NULL mapping, chunk boundaries, payload splitting, and failures; no live API requests.')
finally:
    server.shutdown()
