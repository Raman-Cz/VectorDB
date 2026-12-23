"""A headless Chrome for the tests of the page. It needs only Python, and Chrome itself.

Chrome takes commands as JSON from its file descriptor 3 and answers on 4. A zero byte ends each
message. The commands are described at https://chromedevtools.github.io/devtools-protocol/.
"""
import base64
import glob
import json
import os
import select
import shutil
import subprocess
import tempfile
import time

PLACES = [
    "~/Library/Caches/ms-playwright/chromium_headless_shell-*/*/chrome-headless-shell",
    "~/.cache/ms-playwright/chromium_headless_shell-*/*/chrome-headless-shell",
    "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
    "/Applications/Chromium.app/Contents/MacOS/Chromium",
]
NAMES = ["google-chrome", "google-chrome-stable", "chromium", "chromium-browser", "chrome"]


def find_chrome():
    """The path of a Chrome, or None. The variable VW_CHROME names another one."""
    if os.environ.get("VW_CHROME"):
        return os.environ["VW_CHROME"]
    for place in PLACES:
        found = sorted(glob.glob(os.path.expanduser(place)))
        if found:
            return found[-1]
    return next((path for path in map(shutil.which, NAMES) if path), None)


class Browser:
    def __init__(self, chrome):
        self.folder = tempfile.mkdtemp()
        # The numbers 3 and 4 must be free in the new process, so our own pipes need higher ones.
        low = [os.open(os.devnull, os.O_RDONLY)]
        while low[-1] < 5:
            low.append(os.open(os.devnull, os.O_RDONLY))
        its_input, output = os.pipe()
        self.output = os.fdopen(output, "wb")
        self.input, its_output = os.pipe()

        def give_pipes():
            os.dup2(its_input, 3)
            os.dup2(its_output, 4)

        self.process = subprocess.Popen(
            [chrome, "--headless", "--remote-debugging-pipe", "--user-data-dir=" + self.folder, "--no-first-run", "--disable-gpu",
             "--disable-background-networking", "--host-resolver-rules=MAP * ~NOTFOUND, EXCLUDE 127.0.0.1"],
            preexec_fn=give_pipes, close_fds=False, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for number in [its_input, its_output, *low]:
            os.close(number)
        self.buffer = b""
        self.last_id = 0
        self.on_event = {}  # (session, name) -> function

    def close(self):
        self.send("Browser.close")
        try:
            self.process.wait(10)
        except subprocess.TimeoutExpired:  # it keeps no data that we need
            self.process.kill()
            self.process.wait(10)
        os.close(self.input)
        self.output.close()
        shutil.rmtree(self.folder, ignore_errors=True)  # a helper of Chrome can still write for a moment

    def send(self, method, session=None, **params):
        self.last_id += 1
        message = {"id": self.last_id, "method": method, "params": params}
        if session:
            message["sessionId"] = session
        self.output.write(json.dumps(message).encode() + b"\0")
        self.output.flush()
        return self.last_id

    def call(self, method, session=None, **params):
        wanted = self.send(method, session, **params)
        end = time.monotonic() + 30
        while time.monotonic() < end:
            message = self.read(end)
            if message.get("id") == wanted:
                if "error" in message:
                    raise RuntimeError(f"{method}: {message['error']}")
                return message["result"]
        raise TimeoutError(method)

    def read(self, end):
        while b"\0" not in self.buffer:
            if not select.select([self.input], [], [], max(0, end - time.monotonic()))[0]:
                raise TimeoutError("Chrome does not answer")
            part = os.read(self.input, 1 << 20)
            if not part:
                raise RuntimeError("Chrome stopped")
            self.buffer += part
        text, self.buffer = self.buffer.split(b"\0", 1)
        message = json.loads(text)
        handler = self.on_event.get((message.get("sessionId"), message.get("method")))
        if handler:
            handler(message["params"])
        return message


class Page:
    """One page. `change` gets the text of the document and can answer with (text, policy)."""

    def __init__(self, browser, address, change=None):
        self.browser = browser
        self.complaints = []  # errors of the script, and everything that the policy blocked
        self.target = browser.call("Target.createTarget", url="about:blank")["targetId"]
        self.session = browser.call("Target.attachToTarget", targetId=self.target, flatten=True)["sessionId"]
        self.on("Runtime.exceptionThrown", lambda event: self.complaints.append(event["exceptionDetails"].get("exception", {}).get("description", "an error")))
        self.on("Log.entryAdded", self.keep_blocked)
        for name in ["Runtime", "Log", "Page"]:
            self.call(name + ".enable")
        if change:
            self.on("Fetch.requestPaused", lambda event: self.send_changed(event, change))
            self.call("Fetch.enable", patterns=[{"resourceType": "Document", "requestStage": "Response"}])
        self.size(1440, 900)
        self.call("Page.navigate", url=address)

    def close(self):
        self.browser.call("Target.closeTarget", targetId=self.target)

    def on(self, event, handler):
        self.browser.on_event[(self.session, event)] = handler

    def call(self, method, **params):
        return self.browser.call(method, self.session, **params)

    def keep_blocked(self, event):
        # A failed request also makes an entry. The tests stop servers on purpose, so it does not count.
        if event["entry"]["source"] == "security" or "Content Security Policy" in event["entry"]["text"]:
            self.complaints.append(event["entry"]["text"])

    def send_changed(self, event, change):
        # We are inside of a read, so these commands are sent without a wait for their answers.
        text, policy = change()
        headers = [{"name": "Content-Type", "value": "text/html; charset=utf-8"}, {"name": "Content-Security-Policy", "value": policy}]
        self.browser.send("Fetch.fulfillRequest", self.session, requestId=event["requestId"], responseCode=200, responseHeaders=headers, body=base64.b64encode(text.encode()).decode())

    def size(self, width, height, theme="light"):
        self.call("Emulation.setDeviceMetricsOverride", width=width, height=height, deviceScaleFactor=1, mobile=False)
        self.call("Emulation.setEmulatedMedia", features=[{"name": "prefers-color-scheme", "value": theme}])

    def js(self, code):
        """The value of an expression in the page."""
        answer = self.call("Runtime.evaluate", expression=code, awaitPromise=True, returnByValue=True)
        if "exceptionDetails" in answer:
            raise RuntimeError(f"{code}: {answer['exceptionDetails'].get('exception', {}).get('description')}")
        return answer["result"].get("value")

    def wait(self, code, seconds=15):
        end = time.monotonic() + seconds
        # An error also means "not yet": the script of the page may not run yet.
        while not self.js(f"(() => {{ try {{ return Boolean({code}); }} catch {{ return false; }} }})()"):
            if time.monotonic() > end:
                raise AssertionError(f"did not happen in {seconds} s: {code}")
            time.sleep(0.03)

    def press(self, sign):
        self.call("Input.dispatchKeyEvent", type="keyDown", key=sign, text=sign)
        self.call("Input.dispatchKeyEvent", type="keyUp", key=sign)
