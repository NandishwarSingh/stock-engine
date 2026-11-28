# stock-engine

A low-latency, event-driven equity trading engine in modern C++ for the
IndStocks / IND money API. Real-time tick ingestion, fee-aware decisioning,
a threaded pipeline, and a hard-gated execution layer that defaults to **paper**.

## Build & run

```bash
make        # clang++ -std=c++17 -O2 -pthread, header-only + one TU
make run    # runs the demo (fee engine + simulated pipeline, all paper)
```

Requires only a C++17 compiler. No external dependencies in this v0.

## Design in one picture

```text
 feed thread  ──ticks──►  [SPSC ring] ──►┐
                                          ├─► analysis thread ──signals──► [SPSC] ──► exec thread ──► broker
 news thread  ──news───►  [SPSC ring] ──►┘        │                                      │
                                                  ▼                                      ▼
                                          TickStore + RollingStats            RiskManager gate → PaperBroker
                                          (unordered_map by token)            (LiveBroker is inert)
```

- **Lock-free handoffs.** `SpscQueue` (bounded power-of-two ring, `std::atomic`
  head/tail) moves ticks/news/signals between threads with no locks on the hot path.
- **TickStore**: `unordered_map<token, SymbolState>` behind a `shared_mutex`
  (many readers, one writer). Holds latest tick + streaming stats.
- **Fee engine**: the profitability core. Full IND cost stack (brokerage, STT,
  exchange, SEBI, GST, stamp, CDSL DP) with a numerical breakeven solver.
- **Strategy**: an entry fires only when news sentiment **and** fundamentals
  **and** price-not-already-spiked all agree; exits are decided net-of-all-charges.
- **Risk gate**: per-trade notional cap, daily-loss halt, max open positions,
  kill switch, and a DDPI check that blocks automated delivery sells.

## What is real (v1)

| Component | Status |
|---|---|
| Fee/tax engine + breakeven solver | Real |
| Tick store, rolling/windowed stats | Real |
| SPSC lock-free queues, threaded pipeline | Real |
| **WebSocket market feed** (`wss://ws-prices.indstocks.com`) | Real: hand-rolled RFC 6455 over TCP+OpenSSL (`ws_client.hpp`); REST-poll fallback |
| **News lane** (RSS → symbol match → scorer) | Real: live ET/Moneycontrol RSS; OpenRouter LLM scorer with `OPENROUTER_API_KEY`, keyword fallback without |
| **GUI dashboard** (`http://127.0.0.1:8080`) | Real: POSIX-socket HTTP server, stat tiles / watchlist / positions / event log, light+dark |
| **Fundamentals** | Loaded from `data/fundamentals.json` (values approximate; refresh before trusting) |
| **Backtester** (`./backtest`) | Real: replays 1y of real IndStocks daily candles through the full charge stack |
| Risk gate incl. DDPI block | Real |
| Paper broker (fills via fee engine) | Real |
| **Live order placement** (`POST /order`) | intentionally inert (safety stop) |

## Running

```bash
make                                   # builds stock_engine + backtest + ab_compare
export INDSTOCKS_TOKEN='...'           # your live IndStocks access token
export OPENROUTER_API_KEY='...'        # enables LLM scoring (default model:
                                       #   deepseek/deepseek-v4-flash; override
                                       #   with OPENROUTER_MODEL)
./stock_engine                         # live data, PAPER execution, GUI on :8080
./stock_engine --sim                   # offline demo, no network
./backtest                             # 1y real-data backtest, full charges
./backtest --notional 50000 --target 0.02 --stop 0.015 --hold 15
./ab_compare                           # keyword vs LLM scorer on live headlines
python3 tools/fetch_news.py            # ~1y of dated headlines from GDELT (slow: 1 req/5s)
./score_news --budget 0.50             # batch-score them with BOTH scorers, hard $ cap,
                                       #   resume-safe (appends to data/news_scores.csv)
./backtest --news data/news_scores.csv --use kw    # replay: keyword-driven entries
./backtest --news data/news_scores.csv --use llm   # replay: LLM-driven entries,
                                       #   OpenRouter cost included in charges
```

The LLM scorer sends a static ~200-token rubric as the system prompt on every
call (byte-identical → eligible for DeepSeek/OpenRouter automatic prefix
caching) with reasoning disabled; cost is ~$0.00004 per headline. First A/B run
(12 live headlines): 0 sign flips, but the LLM correctly caught a negative
("quick-commerce spends drag PAT") the keyword scorer missed, and correctly
softened two "profit drops ... but revenue rises" headlines from -1.0 to ~-0.3.
Median latency ~2s: fine for the slow lane, further proof this is not an HFT
signal.

Data files: `data/{RELIANCE,TCS,HDFCBANK,INFY,SBIN}.csv`: 244 real daily candles
each (Jul 2025–Jul 2026) fetched from `/market/historical/1day`. Instrument
tokens from `/market/instruments` (RELIANCE 2885, TCS 11536, HDFCBANK 1333,
INFY 1594, SBIN 3045). The data files aren't in this repository: fetch them
with your own IndStocks token.

## Backtest verdict (READ THIS: it is the whole point)

Three entry strategies, same year of real candles, same fee-aware ±1% net
exits, full IND charge stack. News variants replay **3,975 real dated
headlines** (Google News, Jul 2025–Jul 2026) scored by both scorers
(`score_news`, actual OpenRouter spend $0.13: included in the LLM
strategy's costs):

| Strategy | Trades | Win% | Gross/trade | Net total |
|---|---|---|---|---|
| Momentum proxy | 34 | 32% | **+₹13** | −₹1,410 |
| News → keyword | 169 | 31% | −₹8 | −₹10,579 |
| News → LLM (DeepSeek) | 277 | 30% | −₹13 | **−₹18,627** |
| News → LLM, strict gate (s≥.6, c≥.8) | ~154 | 30% | −₹13 | −₹10,376 |

Every variant's gross P&L per trade is ≈ **zero** (a coin flip); the net loss
per trade ≈ the ~₹54 round-trip charge. More signals → more trades → more
fees → bigger loss. The LLM reads headlines *better* than the keyword list
(verified qualitatively) and it changed nothing, because **by the next open,
public headlines about NSE mega-caps carry no exploitable edge**: the market
had hours to price them. Scorer quality was never the bottleneck; the
information's staleness is. LLM API cost is a rounding error (₹11.69/year).

What could actually move the needle (in order of plausibility): same-day
intraday reaction to timestamped pre-market/live news (needs intraday data),
less-covered small/mid-caps, asymmetric target/stop geometry, longer horizons.
Nothing goes live unless a variant beats **zero** convincingly in paper.

## Real-time source: NSE corporate filings

The backtest's lesson (*next-day media news is worthless on large caps*) points
to the fix: trade the **primary** disclosure, not the rewrite. `nse_feed.hpp`
polls NSE's corporate-announcements API (`/api/corporate-announcements`), which
serves filings **seconds** after they hit the exchange, with a category (`desc`)
and the filing text. It's now the engine's primary news source (media RSS kept as
a wider secondary net). A noise filter drops routine paperwork
("Copy of Newspaper Publication", trading-window notices, etc.) before scoring.

- `./nse_probe [--all]`: pull the latest filings, show age (exchange→now) and
  both scorers' verdicts. Verified live: filings arrive **1–2 seconds old**, and
  the engine caught a real watchlist event (`HDFCBANK {Outcome of Board Meeting}`,
  age 00:00:01) during a paper session.
- The real edge this unlocks needs **market-hours + intraday** action (act on a
  filing within seconds), which daily-bar backtesting can't measure: that's the
  next experiment (`/market/historical/1minute`, 7-day windows).

NSE gate: the API needs a session cookie from the homepage + a browser UA/Referer;
the feed warms a cookie jar and re-warms on rejection.

## Roadmap

1. Run live-data paper sessions during market hours; accumulate a signal log.
2. Add an OpenRouter key (`OPENROUTER_API_KEY`) for real LLM scoring.
3. Refresh `data/fundamentals.json` from a source you trust.
4. Paper-trade for weeks; compare against the backtest baseline.
5. **Go-live checklist**: activate DDPI, arm `LiveBroker`, wire `POST /order`
   behind the RiskManager with per-order confirmation, start with tiny size.

## Honest constraints (read before trusting this with money)

- **You will not win a latency race** through a retail API. News alpha is priced
  in within milliseconds by co-located systems; an LLM round-trip is seconds.
  This engine plays the *seconds-to-hours* event/swing game, where being right
  beats being first.
- **There is no guaranteed 1%.** Trades lose. The `stop_loss_pct` and daily-loss
  halt exist because survival depends on them.
- **Fees dominate at small size.** The demo shows a delivery round trip needs a
  **+1.26% gross** move just to net +1%. Size and product choice matter.
- **DDPI**: automated delivery *sells* are blocked until Instant Sell (DDPI) is
  active on the account. Intraday (MIS) does not need it.
- **Rotate any API token** that has been shared; keep it out of source control.

*Not investment advice. Automated trading risks real capital: you own the outcomes.*

## License

GPL-3.0-or-later. See [LICENSE](./LICENSE).
