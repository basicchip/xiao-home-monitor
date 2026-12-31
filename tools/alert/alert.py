#!/usr/bin/env python3
"""alert.py -- home alert relay for a Linux box on the LAN (e.g. a Raspberry Pi):
Pushover push, plus email if configured. Receives the hub's leak alarms.

Send one now:
    alert.py "Leak at kitchen sink"              emergency (repeats until acknowledged)
    alert.py -p high "Soil2 battery 3.1 V"       loud, once
    alert.py -p normal "test"                    ordinary push
    alert.py --test                              normal-priority test of every channel

Listen for LAN nodes (run by alert.service):
    alert.py --listen
  UDP datagrams to port 52010 (ini: port), plain text:
    ALERT <text>    emergency
    WARN <text>     high
    INFO <text>     normal
  Accepted only from the LAN subnet (ini: lan, default 192.168.1.0/24).
  The same text is not re-sent within REPEAT_SEC (nodes repeat while wet; Pushover emergency repeats on its own).
  The listener answers "OK" so a sender can tell the relay got it.

Escalation: an emergency push that nobody acknowledges within escalate_min
minutes is emailed (if smtp_* is set) with "NOT ACKNOWLEDGED" in the subject.

Config: alert.ini beside this script (chmod 600). Never commit it.
"""
import argparse
import configparser
import ipaddress
import json
import os
import smtplib
import socket
import ssl
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from email.message import EmailMessage

HERE = os.path.dirname(os.path.abspath(__file__))
INI = os.path.join(HERE, "alert.ini")
LOG = os.path.join(HERE, "alert.log")
PORT = 52010                         # defaults; alert.ini may set port / lan
REPEAT_SEC = 300
LAN = ipaddress.ip_network("192.168.1.0/24")
PRIO = {"emergency": 2, "high": 1, "normal": 0}
WORD = {"ALERT": "emergency", "WARN": "high", "INFO": "normal"}


def log(msg):
    line = time.strftime("%Y-%m-%d %H:%M:%S ") + msg
    print(line, flush=True)
    try:
        with open(LOG, "a") as f:
            f.write(line + "\n")
    except OSError:
        pass


def load_cfg():
    cp = configparser.ConfigParser(interpolation=None)
    if not cp.read(INI):
        sys.exit("missing " + INI)
    c = dict(cp["alert"])
    return {k: v.strip().strip('"') for k, v in c.items()}


def pushover(cfg, text, prio, title):
    tok, usr = cfg.get("pushover_token"), cfg.get("pushover_user")
    if not tok or not usr:
        log("pushover: not configured")
        return None
    p = PRIO[prio]
    data = {"token": tok, "user": usr, "message": text, "priority": p,
            "title": title}
    if p == 2:
        data.update(retry=30, expire=3600, sound=cfg.get("emergency_sound", "siren"))
    try:
        req = urllib.request.Request("https://api.pushover.net/1/messages.json",
                                     data=urllib.parse.urlencode(data).encode())
        with urllib.request.urlopen(req, timeout=15) as r:
            res = json.load(r)
        log("pushover: sent %s %r" % (prio, text))
        return res.get("receipt")
    except urllib.error.HTTPError as e:
        try:
            errs = "; ".join(json.load(e).get("errors", []))
        except Exception:
            errs = ""
        log("pushover: FAILED %s %s" % (e, errs))
        return None
    except Exception as e:
        log("pushover: FAILED %s" % e)
        return None


def acknowledged(cfg, receipt):
    url = "https://api.pushover.net/1/receipts/%s.json?token=%s" % (
        receipt, urllib.parse.quote(cfg["pushover_token"]))
    try:
        with urllib.request.urlopen(url, timeout=15) as r:
            return json.load(r).get("acknowledged") == 1
    except Exception as e:
        log("pushover: receipt check failed %s" % e)
        return False


def email(cfg, text, subject):
    host, to = cfg.get("smtp_host"), cfg.get("email_to")
    if not host or not to:
        return
    msg = EmailMessage()
    msg["From"] = cfg.get("smtp_from") or cfg.get("smtp_user")
    msg["To"] = to
    msg["Subject"] = subject
    msg.set_content(text + "\n\n-- alert.py on " + socket.gethostname() + " " + time.strftime("%Y-%m-%d %H:%M:%S"))
    try:
        port = int(cfg.get("smtp_port") or 465)
        ctx = ssl.create_default_context()
        if port == 465:
            s = smtplib.SMTP_SSL(host, port, context=ctx, timeout=20)
        else:
            s = smtplib.SMTP(host, port, timeout=20)
            s.starttls(context=ctx)
        with s:
            if cfg.get("smtp_user"):
                s.login(cfg["smtp_user"], cfg.get("smtp_pass", ""))
            s.send_message(msg)
        log("email: sent %r" % subject)
    except Exception as e:
        log("email: FAILED %s" % e)


def escalate(cfg, receipt, text, title):
    mins = float(cfg.get("escalate_min") or 10)
    time.sleep(mins * 60)
    if acknowledged(cfg, receipt):
        log("pushover: acknowledged %r" % text)
        return
    log("escalate: not acknowledged after %g min %r" % (mins, text))
    email(cfg, text, "NOT ACKNOWLEDGED: " + title + ": " + text)


def send(cfg, text, prio, title="Home alert"):
    receipt = pushover(cfg, text, prio, title)
    if prio != "normal":
        email(cfg, text, "%s: %s" % (title, text))
    if receipt:
        threading.Thread(target=escalate, args=(cfg, receipt, text, title),
                         daemon=True).start()
    return receipt


def listen(cfg):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    port = int(cfg.get("port") or PORT)
    lan = ipaddress.ip_network(cfg.get("lan") or str(LAN), strict=False)
    s.bind(("0.0.0.0", port))
    last = {}
    log("listening on udp %d, accepting %s" % (port, lan))
    while True:
        data, (ip, port) = s.recvfrom(512)
        if ipaddress.ip_address(ip) not in lan:
            continue
        line = data.decode("utf-8", "replace").strip()
        word, _, text = line.partition(" ")
        prio = WORD.get(word.upper())
        if not prio or not text.strip():
            log("ignored from %s: %r" % (ip, line[:80]))
            continue
        text = text.strip()
        s.sendto(b"OK", (ip, port))
        now = time.time()
        if now - last.get(text, 0) < REPEAT_SEC:
            continue
        last[text] = now
        log("from %s: %s %s" % (ip, word.upper(), text))
        cfg = load_cfg()                     # pick up ini edits without a restart
        send(cfg, text, prio)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("text", nargs="*")
    ap.add_argument("-p", "--priority", choices=PRIO, default="emergency")
    ap.add_argument("-t", "--title", default="Home alert")
    ap.add_argument("--listen", action="store_true")
    ap.add_argument("--test", action="store_true")
    a = ap.parse_args()
    cfg = load_cfg()
    if a.listen:
        listen(cfg)
    elif a.test:
        pushover(cfg, "alert.py test from " + socket.gethostname(), "normal", "Home alert test")
        email(cfg, "alert.py test from " + socket.gethostname(), "Home alert test")
    elif a.text:
        receipt = send(cfg, " ".join(a.text), a.priority, a.title)
        if receipt:
            log("waiting to check acknowledgement (Ctrl-C to skip)")
            try:
                escalate(cfg, receipt, " ".join(a.text), a.title)
            except KeyboardInterrupt:
                pass
    else:
        ap.print_help()


if __name__ == "__main__":
    main()
