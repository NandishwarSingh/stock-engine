// stock-engine live app (paper trading only).
//
//   ./stock_engine              live data: WS feed (REST fallback) + news lane
//                               + GUI at http://127.0.0.1:8080  — needs
//                               INDSTOCKS_TOKEN in the environment
//   ./stock_engine --sim        offline simulated pipeline demo (no network)
//   ./stock_engine --fees       fee/breakeven tables only
// Options: --rest-only  --port N  --seconds N (auto-stop, for tests)
#include "fees.hpp"
#include "engine.hpp"
#include "tick_store.hpp"
#include "strategy.hpp"
#include "risk.hpp"
#include "broker.hpp"
#include "feed.hpp"
#include "news.hpp"
#include "nse_feed.hpp"
#include "state_store.hpp"
#include "http_server.hpp"

#include <nlohmann/json.hpp>
#include <iostream>
#include <iomanip>
#include <fstream>
#include <thread>
#include <chrono>
#include <mutex>
#include <csignal>
#include <cstdlib>
#include <unordered_set>

using namespace se;

static std::atomic<bool> g_run{true};
static void on_sigint(int) { g_run.store(false); }

#include "watchlist.hpp"

static bool load_fundamentals(EventDrivenStrategy& strat, const std::string& path) {
    std::ifstream f(path);
    if (!f) return false;
    try {
        nlohmann::json j; f >> j;
        for (auto& [sym, v] : j.at("symbols").items()) {
            Fundamentals fn;
            fn.pe             = v.value("pe", 0.0);
            fn.sector_pe      = v.value("sector_pe", 0.0);
            fn.roe            = v.value("roe", 0.0);
            fn.debt_to_equity = v.value("debt_to_equity", 0.0);
            fn.eps_growth_yoy = v.value("eps_growth_yoy", 0.0);
            fn.valid = fn.pe > 0.0;
            strat.set_fundamentals(sym, fn);
        }
        return true;
    } catch (const std::exception& e) {
        std::cerr << "fundamentals: parse error: " << e.what() << "\n";
        return false;
    }
}

static void fee_demo() {
    FeeEngine fees;
    const int qty = 100; const double buy = 1000.0;
    std::cout << "\n=== FEE ENGINE: buy " << qty << " @ Rs " << buy << " ===\n"
              << std::fixed << std::setprecision(2);
    for (Product p : { Product::Delivery, Product::Intraday }) {
        const double be  = fees.sell_price_for_pct(buy, qty, p, Exchange::NSE, 0.0);
        const double t1  = fees.sell_price_for_pct(buy, qty, p, Exchange::NSE, 0.01);
        std::cout << "  " << to_str(p) << ": breakeven " << be << " (+"
                  << (be / buy - 1) * 100 << "%), +1% net needs " << t1 << " (+"
                  << (t1 / buy - 1) * 100 << "% gross)\n";
    }
}

int main(int argc, char** argv) {
    bool sim = false, fees_only = false, rest_only = false;
    uint16_t port = 8080;
    int seconds = 0;   // 0 = run until Ctrl-C
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--sim") sim = true;
        else if (a == "--fees") fees_only = true;
        else if (a == "--rest-only") rest_only = true;
        else if (a == "--port"    && i + 1 < argc) port    = (uint16_t)std::atoi(argv[++i]);
        else if (a == "--seconds" && i + 1 < argc) seconds = std::atoi(argv[++i]);
    }

    if (fees_only) { fee_demo(); return 0; }

    // Line-buffer stdout so logs appear live even when redirected to a file/pipe.
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::cout.setf(std::ios::unitbuf);

    std::signal(SIGINT, on_sigint);

    // ---- shared wiring (both modes) ---------------------------------------
    FeeEngine fees;
    TickStore ticks;
    StateStore state;

    StrategyConfig scfg;
    scfg.product = Product::Intraday;   // DDPI inactive on the real account
    scfg.exch = Exchange::NSE;
    scfg.default_qty = 10;
    EventDrivenStrategy strat(scfg, fees);
    if (!load_fundamentals(strat, "data/fundamentals.json"))
        std::cerr << "warning: data/fundamentals.json not loaded — "
                     "news signals will not pass the fundamentals gate\n";

    RiskLimits lim; lim.max_notional_per_trade = 20000; lim.max_daily_loss = 5000;
    lim.max_open_positions = 5; lim.ddpi_active = false;
    RiskManager risk(lim);
    PaperBroker broker(100000.0, fees);
    Engine engine(ticks, strat, risk, broker, fees);

    std::mutex io_mu;
    auto log = [&](const std::string& s) {
        { std::lock_guard<std::mutex> lk(io_mu); std::cout << "  " << s << "\n"; }
        state.event(s);
    };
    engine.set_logger(log);

    std::vector<Instrument> watch;
    for (const auto& w : WATCH) {
        watch.push_back(Instrument{ w.sym, w.token, Exchange::NSE });
        engine.register_instrument(watch.back());
    }

    HttpServer gui(state, port);
    if (!gui.start()) { std::cerr << "GUI: failed to bind 127.0.0.1:" << port << "\n"; return 1; }
    std::cout << "GUI     -> http://127.0.0.1:" << port << "\n";

    engine.start();

    // GUI refresher: positions, tiles, watchlist snapshot twice a second.
    std::thread gui_th([&] {
        while (g_run.load()) {
            for (const auto& w : WATCH)
                if (auto s = ticks.snapshot(w.token))
                    state.price(w.token, w.sym, s->last.ltp, s->zscore_recent);
            std::vector<StateStore::PosRow> rows;
            for (const auto& p : engine.open_positions()) {
                StateStore::PosRow r;
                r.symbol = p.symbol; r.qty = p.qty; r.entry = p.entry;
                r.target = strat.target_exit_price(p.entry, p.qty);
                if (auto s = ticks.latest(p.token)) r.ltp = s->ltp;
                if (r.ltp > 0)
                    r.net_now = fees.round_trip(r.entry, r.ltp, r.qty,
                                                scfg.product, scfg.exch).net_pnl;
                rows.push_back(r);
            }
            state.positions(std::move(rows));
            state.tiles(broker.cash(), risk.day_pnl(), engine.signals(), engine.orders());
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    });

    if (sim) {
        // ---- offline demo -------------------------------------------------
        state.set_static("PAPER-SIM", "simulated", "none");
        std::cout << "mode    -> SIM (offline demo)\n";
        auto push = [&](int32_t tok, double px) {
            engine.submit_tick(Tick{ tok, px, px - 0.05, px + 0.05, now_ns() });
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        };
        for (double px : { 1327.0, 1326.5, 1327.4, 1328.0, 1327.2, 1327.8 }) push(2885, px);
        engine.submit_news(NewsEvent{ "RELIANCE",
            "Reliance wins large export order; guidance raised", 0.8, 0.72, now_ns() });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        for (double px : { 1331.0, 1337.0, 1344.0, 1352.0 }) push(2885, px);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!seconds) seconds = 5;   // sim defaults to a short bounded run
    } else {
        // ---- live data ----------------------------------------------------
        const char* tok = std::getenv("INDSTOCKS_TOKEN");
        if (!tok || !*tok) {
            std::cerr << "error: INDSTOCKS_TOKEN not set (export INDSTOCKS_TOKEN=...)\n";
            g_run.store(false); gui_th.join(); engine.stop(); gui.stop();
            return 1;
        }
        const std::string token = tok;

        TickSink sink = [&](const Tick& t) { engine.submit_tick(t); };
        FeedLog  flog = log;

        std::unique_ptr<IFeed> feed;
        if (!rest_only) {
            feed = std::make_unique<WsFeed>(token, watch, sink, flog);
            if (!feed->start()) {
                log("feed: WS failed, falling back to REST polling");
                feed.reset();
            }
        }
        if (!feed) {
            feed = std::make_unique<RestPollFeed>(token, watch, sink, flog, 1000);
            feed->start();
        }

        SymbolMatcher matcher;
        for (const auto& w : WATCH) {
            std::vector<std::string> kws{ w.kw1 };
            if (w.kw2 && *w.kw2) kws.push_back(w.kw2);
            matcher.add(w.sym, std::move(kws));
        }
        const std::string scorer_name = make_scorer()->name();
        auto news_sink = [&](const NewsEvent& e) {
            log("news    " + e.symbol + " [" + std::to_string(e.sentiment).substr(0, 5) +
                "/" + std::to_string(e.confidence).substr(0, 4) + "] " + e.headline);
            engine.submit_news(e);
        };

        // PRIMARY source: NSE corporate filings — the exchange-level primary
        // disclosure, seconds old, not a media rewrite. This is the source the
        // backtest showed we actually need.
        std::unordered_set<std::string> watch_syms;
        for (const auto& w : WATCH) watch_syms.insert(w.sym);
        NseAnnouncementFeed nse(watch_syms, make_scorer(), news_sink, flog, 3000);
        nse.start();

        // SECONDARY: media RSS, as a wider net (lower priority, known to lag).
        NewsLane news({
            "https://economictimes.indiatimes.com/markets/rssfeeds/1977021501.cms",
            "https://www.moneycontrol.com/rss/buzzingstocks.xml",
        }, std::move(matcher), make_scorer(), news_sink, flog, 60);
        news.start();

        state.set_static("PAPER", std::string(feed->name()) + "+NSE-filings", scorer_name);
        std::cout << "mode    -> LIVE DATA, PAPER EXECUTION (feed: " << feed->name()
                  << ", scorer: " << scorer_name << ")\n"
                  << "Ctrl-C to stop.\n";

        // main wait
        const auto t0 = std::chrono::steady_clock::now();
        while (g_run.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            if (seconds &&
                std::chrono::steady_clock::now() - t0 > std::chrono::seconds(seconds))
                g_run.store(false);
        }
        // Shutdown: abort in-flight HTTP/LLM calls, signal the lanes, print the
        // summary, then hard-exit. std::thread can't be timed-joined, and these
        // lanes may be mid-request against a slow endpoint; for a leaf process,
        // flush-then-_Exit is the clean, bounded way out (OS reclaims all).
        g_run.store(false);
        http_abort_flag().store(true);
        news.signal_stop();
        nse.signal_stop();
        std::cout << "\nsignals " << engine.signals() << " | orders " << engine.orders()
                  << " | paper cash Rs " << std::fixed << std::setprecision(2)
                  << broker.cash() << "\n" << std::flush;
        std::_Exit(0);
    }

    // sim epilogue
    const auto t0 = std::chrono::steady_clock::now();
    while (g_run.load() &&
           std::chrono::steady_clock::now() - t0 < std::chrono::seconds(seconds))
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    g_run.store(false);
    gui_th.join(); engine.stop(); gui.stop();
    std::cout << "\nsignals " << engine.signals() << " | orders " << engine.orders()
              << " | paper cash Rs " << std::fixed << std::setprecision(2)
              << broker.cash() << "\n";
    return 0;
}
