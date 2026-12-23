#!/usr/bin/env python3
"""Tests the page of `vecwell serve --dashboard` with the real server in a real, headless browser.

    dashboard_test.py <vecwell program>             runs the tests
    dashboard_test.py <vecwell program> --planted   breaks the page on purpose. Each time, the named test must fail

Without a Chrome on this machine, the exit code is 77, and ctest shows the test as skipped.
"""
import base64
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import traceback
import urllib.error
import urllib.request

from browser import Browser, Page, find_chrome

PAGE = pathlib.Path(__file__).resolve().parents[2] / "src" / "server" / "dashboard.html"
SKIPPED = 77
KEY = "a-key-with-enough-letters"
BIG = 9007199254740993  # 2^53 + 1. JavaScript rounds it to 9007199254740992
ATTACK = "<img src=x onerror=window.hacked=1><script>window.hacked=1</script>"


class Server:
    def __init__(self, program, key=None):
        self.folder = tempfile.mkdtemp()
        self.key = key
        variables = {name: value for name, value in os.environ.items() if name != "VECWELL_API_KEY"}
        if key:
            variables["VECWELL_API_KEY"] = key
        self.process = subprocess.Popen([program, "serve", self.folder + "/db", "--port", "0", "--dashboard"], stdout=subprocess.PIPE, text=True, env=variables)
        self.address = self.process.stdout.readline().split()[-1]

    def stop(self):
        self.process.terminate()
        self.process.wait(20)
        self.process.stdout.close()
        shutil.rmtree(self.folder, ignore_errors=True)

    def post(self, path, body):
        headers = {"Content-Type": "application/json"}
        if self.key:
            headers["Authorization"] = "Bearer " + self.key
        request = urllib.request.Request(self.address + "/v1/" + path, json.dumps(body).encode(), headers)
        try:
            return json.load(urllib.request.urlopen(request, timeout=20))
        except urllib.error.HTTPError as error:
            raise RuntimeError(f"{path}: {error.read().decode()}") from error

    def collection(self, name, rows, **schema):
        self.post("collections", {"name": name, **schema})
        self.post(f"collections/{name}/rows/put", {"rows": rows})


def fill(server):
    v1 = {"v1": {"dim": 2, "metric": "cosine"}}
    notes = [{"id": f"n{i:02}", "text": f"The pump number {i} is new", "metadata": {"year": 2000 + i % 4}} for i in range(40)]
    for row in notes[:30]:
        row["vector"] = [1, int(row["id"][1:])]
    server.collection("notes", notes, vectors=v1, text=["body"], fields={"year": "int"})
    server.collection("hostile", [
        {"id": ATTACK, "text": ATTACK + " pump", "metadata": {ATTACK: ATTACK, "__proto__": {"pump": 1}}, "vector": [1, 1]},
        {"id": "W" * 512, "text": "pump " + "W" * 3000, "metadata": {"k" * 300: "v" * 3000}},
        {"id": "a\u202eb", "text": "\u6c34\u6cf5\u505c\u4e86 pump \u092a\u0902\u092a", "metadata": {"big": BIG}},
        {"id": "near", "text": "pump", "metadata": {"big": BIG - 1}},
        {"id": "it's", "text": "it's a pump"},
    ], vectors={"v1": {"dim": 2, "metric": "l2", "model": ATTACK}}, text=["body"])
    server.collection("constructor", [{"id": "far", "vector": [1e17, 0]}, {"id": "none"}], vectors={"v1": {"dim": 2, "metric": "dot"}})


def open_page(world, collection, server=None):
    page = Page(world["browser"], (server or world["server"]).address + "/#collection=" + collection, world["change"])
    world["pages"].append(page)
    return page


def ready(page):
    page.wait("document.querySelector('#names [aria-current]') && !$('pages').hidden")


def search(page, **fields):
    for name, value in fields.items():
        page.js(f"void ($({json.dumps(name.replace('_', '-'))}).value = {json.dumps(value)})")
    page.js("showVectorBoxes(); $('answer').hidden = true; search()")


def text(page, selector):
    return page.js(f"[...document.querySelectorAll({json.dumps(selector)})].map((one) => one.textContent).join('|')")


def run_command(command):
    """The JSON that a command of the page prints when somebody pastes it into a terminal."""
    done = subprocess.run(["sh", "-c", command], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
    assert done.returncode == 0 and done.stdout.startswith(b"{") and b'"error"' not in done.stdout, done.stdout
    return json.loads(done.stdout)


# --- The tests. Each gets a world with a browser and a server with rows. ---


def data_never_becomes_html(world):
    page = open_page(world, "hostile")
    ready(page)
    search(page, words="pump")
    page.js("document.querySelectorAll('#results .id, #list .id').forEach((one) => one.click())")
    page.wait("document.querySelectorAll('.full h3').length === 10")
    assert page.js("window.hacked === undefined")
    assert page.js("document.querySelectorAll('img, iframe, #panes script').length") == 0
    assert ATTACK in text(page, "#results .id")
    assert ATTACK in text(page, "#about-list")
    assert "a[U+202E]b" in text(page, "#results .id"), "a sign that turns the text is shown"


def the_sum_of_the_account_is_correct(world):
    page = open_page(world, "notes")
    ready(page)
    search(page, vector_kind="numbers", numbers="[1, 0]", filter='{"gte": ["year", 2002]}', k="3")
    # 40 rows, 20 of them from 2002 or later, and the last 10 rows have no vector: 6 of these 20.
    assert text(page, "#account b") == "40|20|6|14", text(page, "#account b")
    assert text(page, "#results .id") == "n02|n03|n06"
    assert text(page, "#sentence") == "These are the best 3 rows. Every row that could match was compared."
    search(page, vector_kind="", words="number", filter='{"eq": ["yaer", 1]}')
    assert text(page, "#account b") == "40|40|0|0", text(page, "#account b")
    assert "yaer" in text(page, "#answer-notes .warn")


def an_answer_that_is_not_exact_says_so(world):
    page = open_page(world, "notes")
    ready(page)
    page.js("""{ const real = window.fetch; window.fetch = async (path, options) => {
        const reply = await real(path, options);
        return path.endsWith("/search") ? new Response(JSON.stringify({...await reply.json(), ...window.different})) : reply; }; }""")
    page.js("void (window.different = {exact: false, method: 'graph'})")
    search(page, vector_kind="like", like="n01")
    assert "A better one may exist" in text(page, "#sentence")
    assert "a part was compared" in text(page, "#account")
    page.js("void (window.different = {exact: false, stopped_early: true})")
    search(page)
    assert "ran out of time" in text(page, "#sentence")


def found_words_are_marked(world):
    page = open_page(world, "hostile")
    ready(page)
    search(page, words="PUMP \u6c34\u6cf5 \u092a\u0902\u092a")
    assert "\u6c34\u6cf5|pump|\u092a\u0902\u092a" in text(page, "#results mark"), text(page, "#results mark")


def large_numbers_keep_their_digits(world):
    page = open_page(world, "hostile")
    ready(page)
    search(page, words="pump", filter=f'{{"eq": ["big", {BIG}]}}')
    assert text(page, "#results .id") == "a[U+202E]b", "the filter must not match the row with 1 less"
    assert str(BIG) in text(page, "#results .facts")
    page = open_page(world, "constructor")
    ready(page)
    search(page, vector_kind="numbers", numbers="1e17 0")
    assert text(page, "#results .score") == "1.00e+34", text(page, "#results .score")


def the_curl_command_gives_the_same_answer(world):
    if not shutil.which("curl"):
        return
    page = open_page(world, "hostile")
    ready(page)
    search(page, words="it's", vector_kind="numbers", numbers="1,1", filter='{"ne": ["big", 1]}')
    answer = run_command(text(page, "#curl"))
    assert len(answer["results"]) == 2 and len(answer["results"]) == page.js("document.querySelectorAll('#results > li').length")
    assert answer["results"][0]["id"] in text(page, "#results .id")


def the_key_stays_in_memory(world):
    server = Server(world["program"], KEY)
    try:
        server.collection("notes", [{"id": "a", "text": "pump"}], text=["body"])
        page = open_page(world, "notes", server)
        page.wait("!$('key-form').hidden")
        for key in ["wrong-key-with-letters", KEY]:
            page.js(f"$('key').value = '{key}'; $('key-form').requestSubmit()")
            page.wait("$('key-error').textContent" if key != KEY else "$('key-form').hidden")
        ready(page)
        search(page, words="pump")
        assert "$VECWELL_API_KEY" in text(page, "#curl")
        kept = page.js("""JSON.stringify([localStorage, sessionStorage].flatMap((storage) => Array.from({length: storage.length}, (_, at) => storage.getItem(storage.key(at))))
            .concat(document.cookie, location.href, document.documentElement.outerHTML, $('key').value))""")
        assert KEY not in kept
    finally:
        server.stop()


def the_first_commands_work(world):
    server = Server(world["program"])
    try:
        page = open_page(world, "", server)
        page.wait("document.querySelectorAll('#first-steps pre').length === 3")
        assert "empty" in text(page, "#verdict")
        if not shutil.which("curl"):
            return
        for command in text(page, "#first-steps pre").split("|"):
            run_command(command)
        ready(page)
        page.wait("document.querySelectorAll('#list li').length === 2")
        server.process.terminate()
        page.wait("$('verdict').textContent.includes('does not answer')")
        assert text(page, "#cell-rows") == "2", "the page keeps what it knew"
    finally:
        server.stop()


def a_purge_is_done_only_when_the_server_says_so(world):
    page = open_page(world, "notes")
    ready(page)
    world["server"].post("collections/notes/rows/put", {"rows": [{"id": "z", "text": "x"}]})
    world["server"].post("admin/flush", {})  # only a row in a file counts as deleted
    world["server"].post("collections/notes/rows/delete", {"ids": ["z"]})
    page.wait("$('about-list').textContent.includes('1 deleted')")
    page.js("""{ window.held = true; const real = window.fetch; window.fetch = async (path, options) => {
        const reply = await real(path, options);
        return path === "/v1/stats" && window.held ? new Response(JSON.stringify({...await reply.json(), purged_seq: 0})) : reply; }; }""")
    page.js("$('purge').click()")
    page.wait("$('purge-answer').textContent.includes('purged_seq is 0 of ')")
    assert page.js("$('purge').disabled")
    page.js("void (window.held = false)")
    page.wait("$('purge-answer').textContent.startsWith('Done at')")
    page.wait("!$('purge').disabled")
    page.wait("!$('about-list').textContent.includes('deleted')", 5)  # a purge changes a collection without a new seq


def the_slash_goes_to_the_search(world):
    page = open_page(world, "notes")
    ready(page)
    page.press("/")
    assert page.js("document.activeElement.id") == "words"
    page.press("/")
    assert page.js("$('words').value") == "/", "inside of a field it is a normal letter"


# Every text on the page with a contrast below 4.5 to 1.
WEAK_TEXTS = """(() => {
  const parse = (color) => color.match(/[\\d.]+/g).map(Number);
  const light = (color) => parse(color).slice(0, 3).map((part) => part / 255).map((part) => part <= 0.04045 ? part / 12.92 : ((part + 0.055) / 1.055) ** 2.4).reduce((sum, part, at) => sum + part * [0.2126, 0.7152, 0.0722][at], 0);
  const behind = (element) => { for (; element; element = element.parentElement) { const color = getComputedStyle(element).backgroundColor; if (parse(color)[3] !== 0) return color; } return "rgb(255, 255, 255)"; };
  const weak = [];
  const walk = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
  while (walk.nextNode()) {
    const element = walk.currentNode.parentElement;
    if (!walk.currentNode.data.trim() || !element.checkVisibility() || element.closest("script, option")) continue;
    const [one, two] = [light(getComputedStyle(element).color), light(behind(element))].sort((a, b) => b - a);
    if ((one + 0.05) / (two + 0.05) < 4.5) weak.push(element.id + " " + walk.currentNode.data.slice(0, 30));
  }
  return weak.join("|");
})()"""


def it_fits_and_can_be_read(world):
    page = open_page(world, "hostile")
    ready(page)
    search(page, words="pump", filter='{"ne": ["yaer", 1]}')
    page.js("document.querySelectorAll('#results .id, #list .id').forEach((one) => one.click())")
    page.wait("document.querySelectorAll('.full h3').length === 10")
    page.js("stats.state = 'read_only', stats.reason = 'x', stats.job_error = 'y', stats.recovery.dropped_bytes = 1, showState(), showUpkeep()")
    for width, height in [(1440, 900), (1024, 768), (390, 844)]:
        for theme in ["light", "dark"]:
            page.size(width, height, theme)
            assert page.js("document.documentElement.scrollWidth <= innerWidth"), f"{width} scrolls sideways"
            weak = page.js(WEAK_TEXTS)
            assert not weak, f"{width} {theme}: {weak}"


def only_ready_is_called_ready(world):
    page = open_page(world, "hostile")
    ready(page)
    for state in ["read_only", "folder_gone", "a state of a later version"]:
        page.js(f"stats.state = '{state}', stats.reason = 'because of the test', showState(), showUpkeep()")
        assert not page.js("document.getElementById('verdict-text').textContent").startswith("Ready"), state
        assert "because of the test" in page.js("document.getElementById('notices').textContent"), state


TESTS = [data_never_becomes_html, the_sum_of_the_account_is_correct, an_answer_that_is_not_exact_says_so, found_words_are_marked, large_numbers_keep_their_digits,
         the_curl_command_gives_the_same_answer, the_key_stays_in_memory, the_first_commands_work, a_purge_is_done_only_when_the_server_says_so,
         the_slash_goes_to_the_search, only_ready_is_called_ready, it_fits_and_can_be_read]

# What we break, the text in the page, the wrong text, and the test that must notice it.
PLANTED = [
    ("data is read as HTML", "element.append(...children.map((child) => child instanceof Node ? child : String(child)));",
     "for (const child of children) child instanceof Node ? element.append(child) : element.insertAdjacentHTML('beforeend', child);", data_never_becomes_html),
    ("turning signs are hidden", "`[U+${", "`${", data_never_becomes_html),
    ("rows without a vector are counted as compared", "passing.total - without", "passing.total", the_sum_of_the_account_is_correct),
    ("unknown fields are not named", "answer.unknown_fields.map(", "[].map(", the_sum_of_the_account_is_correct),
    ("a graph answer is called the best", "if (!exact) return", "if (false) return", an_answer_that_is_not_exact_says_so),
    ("an early stop is not named", "if (stopped) return", "if (false) return", an_answer_that_is_not_exact_says_so),
    ("pairs of characters are not found", "unit.isCjk && next?.isCjk", "false", found_words_are_marked),
    ("whole numbers are rounded", "JSON.rawJSON(context.source)", "value", large_numbers_keep_their_digits),
    ("the filter is written again", '`"filter":${filter}`', '`"filter":${JSON.stringify(JSON.parse(filter))}`', large_numbers_keep_their_digits),
    ("a quote ends the command", """body.replaceAll("'", "'\\\\''")""", "body", the_curl_command_gives_the_same_answer),
    ("the key goes to the storage", "key = typed;", "key = typed; localStorage.setItem('key', key);", the_key_stays_in_memory),
    ("a lost server is not named", 'gone = error.code === "gone"', "gone = false; return", the_first_commands_work),
    ("a purge is done too early", "stats.purged_seq < purgeTarget", "false", a_purge_is_done_only_when_the_server_says_so),
    ("the numbers of a collection are old", "stats.seq + JSON.stringify(collections.get(name))", "String(stats.seq)", a_purge_is_done_only_when_the_server_says_so),
    ("a slash in a field is lost", 'event.target.closest("input, textarea, select")', "false", the_slash_goes_to_the_search),
    ("an unknown state looks healthy", 'if (stats.state !== "ready") return', 'if (stats.state === "read_only") return', only_ready_is_called_ready),
    ("grey text is too weak", "--muted: #55605c", "--muted: #87918d", it_fits_and_can_be_read),
    ("long words make the page wide", "unicode-bidi: isolate; overflow-wrap: anywhere;", "unicode-bidi: isolate; white-space: nowrap;", it_fits_and_can_be_read),
]


def broken_page(old, new):
    """The page with one mistake, and a policy that allows it."""
    page = PAGE.read_text(encoding="utf-8")
    assert old in page, f"the page has no {old!r}"
    page = page.replace(old, new)

    def hash_of(tag):
        content = re.search(f"<{tag}>(.*)</{tag}>", page, re.S).group(1)
        return base64.b64encode(hashlib.sha256(content.encode()).digest()).decode()

    return page, f"default-src 'none'; script-src 'sha256-{hash_of('script')}'; style-src 'sha256-{hash_of('style')}'; connect-src 'self'"


def run(test, world):
    """The error of one test, or None."""
    world["pages"] = []
    try:
        test(world)
        complaints = [one for page in world["pages"] for one in page.complaints]
        assert not complaints, f"the browser complains: {complaints}"
    except (AssertionError, RuntimeError, TimeoutError):
        return traceback.format_exc()
    finally:
        for page in world["pages"]:
            page.close()
    return None


def main():
    program = os.path.abspath(sys.argv[1])
    chrome = find_chrome()
    if not chrome:
        print("skipped: there is no Chrome here. Set VW_CHROME to its path")
        return SKIPPED
    server, browser = Server(program), Browser(chrome)
    world = {"program": program, "server": server, "browser": browser, "change": None}
    failed = 0
    try:
        fill(server)
        if "--planted" in sys.argv:
            for name, old, new, test in PLANTED:
                changed = broken_page(old, new)
                world["change"] = lambda changed=changed: changed
                noticed = run(test, world)
                failed += not noticed
                print("noticed" if noticed else "NOT NOTICED", "-", name)
        else:
            for test in TESTS:
                error = run(test, world)
                failed += error is not None
                print("FAILED" if error else "ok", "-", test.__name__.replace("_", " "))
                if error:
                    print(error)
    finally:
        server.stop()
        browser.close()
    print(f"{failed} problems")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
