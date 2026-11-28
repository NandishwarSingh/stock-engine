#!/usr/bin/env python3
"""Fetch ~1 year of dated headlines for the watchlist from Google News RSS
(supports after:/before: date operators; ~100 items per query).

5 symbols x 13 month-windows = 65 polite requests (~2.5 min).
Output: data/news_ALL.csv (date,symbol,title) — title last, commas safe.
Dedupe: normalized-title prefix, and at most 6 headlines per symbol-day so a
single event can't flood the scorer budget.
"""
import html, re, time, urllib.parse, urllib.request
from email.utils import parsedate_to_datetime

QUERIES = {
    "RELIANCE": '"Reliance Industries"',
    "TCS":      '"Tata Consultancy" OR "TCS"',
    "HDFCBANK": '"HDFC Bank"',
    "INFY":     '"Infosys"',
    "SBIN":     '"State Bank of India" OR "SBI"',
}
MATCH = {
    "RELIANCE": ["reliance"],
    "TCS":      ["tcs", "tata consultancy"],
    "HDFCBANK": ["hdfc bank", "hdfcbank"],
    "INFY":     ["infosys", "infy "],
    "SBIN":     ["state bank", "sbi "],
}
WINDOWS = [("2025-07-22", "2025-08-01"), ("2025-08-01", "2025-09-01"),
           ("2025-09-01", "2025-10-01"), ("2025-10-01", "2025-11-01"),
           ("2025-11-01", "2025-12-01"), ("2025-12-01", "2026-01-01"),
           ("2026-01-01", "2026-02-01"), ("2026-02-01", "2026-03-01"),
           ("2026-03-01", "2026-04-01"), ("2026-04-01", "2026-05-01"),
           ("2026-05-01", "2026-06-01"), ("2026-06-01", "2026-07-01"),
           ("2026-07-01", "2026-07-18")]

MAX_PER_DAY = 6

def norm(t):
    t = html.unescape(t)
    t = re.sub(r"\s+-\s+[^-]{2,40}$", "", t)     # strip trailing " - Source"
    t = re.sub(r"\s+", " ", t).replace('"', "").replace("\n", " ").strip()
    return t

def main():
    rows, seen, perday = [], set(), {}
    n = 0
    for sym, q in QUERIES.items():
        for (a, b) in WINDOWS:
            n += 1
            url = ("https://news.google.com/rss/search?q=" +
                   urllib.parse.quote(f"{q} after:{a} before:{b}") +
                   "&hl=en-IN&gl=IN&ceid=IN:en")
            try:
                req = urllib.request.Request(url, headers={"User-Agent": "stock-engine/0.1"})
                with urllib.request.urlopen(req, timeout=30) as r:
                    xml = r.read().decode("utf-8", "replace")
            except Exception as e:
                print(f"[{n:2d}/65] {sym:9s} {a}: FETCH FAIL {e}", flush=True)
                time.sleep(3)
                continue
            items = re.findall(r"<item>(.*?)</item>", xml, re.S)
            kept = 0
            for it in items:
                tm = re.search(r"<title>(.*?)</title>", it, re.S)
                dm = re.search(r"<pubDate>(.*?)</pubDate>", it, re.S)
                if not tm or not dm:
                    continue
                title = norm(tm.group(1))
                try:
                    date = parsedate_to_datetime(dm.group(1)).strftime("%Y-%m-%d")
                except Exception:
                    continue
                if len(title) < 25:
                    continue
                low = title.lower() + " "
                if not any(k in low for k in MATCH[sym]):
                    continue
                key = (sym, low[:60])
                if key in seen:
                    continue
                dk = (sym, date)
                if perday.get(dk, 0) >= MAX_PER_DAY:
                    continue
                seen.add(key)
                perday[dk] = perday.get(dk, 0) + 1
                rows.append((date, sym, title))
                kept += 1
            print(f"[{n:2d}/65] {sym:9s} {a}: {len(items):3d} items, {kept:3d} kept",
                  flush=True)
            time.sleep(1.5)

    rows.sort()
    with open("data/news_ALL.csv", "w") as f:
        f.write("date,symbol,title\n")
        for d, s, t in rows:
            f.write(f"{d},{s},{t}\n")
    print(f"TOTAL {len(rows)} symbol-headlines -> data/news_ALL.csv")

if __name__ == "__main__":
    main()
