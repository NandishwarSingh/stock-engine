// Batch-score historical headlines with BOTH scorers (keyword + OpenRouter).
//
//   OPENROUTER_API_KEY=... ./score_news [--budget 0.50] [--threads 6]
//                                        [--in data/news_ALL.csv]
//                                        [--out data/news_scores.csv]
//
// Resume-safe: already-scored titles in --out are skipped, so re-running after
// an interruption (or a budget stop) continues where it left off. The budget
// is a HARD cap on cumulative OpenRouter spend measured from the API's own
// usage.cost, including whatever previous runs already wrote into --out.
#include "news.hpp"
#include <fstream>
#include <sstream>
#include <iostream>
#include <iomanip>
#include <vector>
#include <thread>
#include <atomic>
#include <mutex>
#include <unordered_set>
#include <cstdlib>

using namespace se;

struct Row { std::string date, symbol, title; };

int main(int argc, char** argv) {
    double budget = 0.50; int nthreads = 6;
    std::string in = "data/news_ALL.csv", out = "data/news_scores.csv";
    std::string model = "deepseek/deepseek-v4-flash";
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--budget"  && i + 1 < argc) budget   = std::stod(argv[++i]);
        else if (a == "--threads" && i + 1 < argc) nthreads = std::atoi(argv[++i]);
        else if (a == "--in"      && i + 1 < argc) in    = argv[++i];
        else if (a == "--out"     && i + 1 < argc) out   = argv[++i];
        else if (a == "--model"   && i + 1 < argc) model = argv[++i];
    }
    const char* key = std::getenv("OPENROUTER_API_KEY");
    if (!key || !*key) { std::cerr << "OPENROUTER_API_KEY not set\n"; return 1; }

    // ---- load input -------------------------------------------------------
    std::vector<Row> rows;
    {
        std::ifstream f(in);
        if (!f) { std::cerr << "cannot open " << in << "\n"; return 1; }
        std::string line; std::getline(f, line);        // header
        while (std::getline(f, line)) {
            const size_t c1 = line.find(',');
            const size_t c2 = line.find(',', c1 + 1);
            if (c1 == std::string::npos || c2 == std::string::npos) continue;
            rows.push_back(Row{ line.substr(0, c1),
                                line.substr(c1 + 1, c2 - c1 - 1),
                                line.substr(c2 + 1) });
        }
    }

    // ---- resume: skip already-scored, recover prior spend -----------------
    std::unordered_set<size_t> done;
    double spent = 0.0;
    bool have_out = false;
    {
        std::ifstream f(out);
        if (f) {
            have_out = true;
            std::string line; std::getline(f, line);
            while (std::getline(f, line)) {
                // date,symbol,kw_s,kw_c,llm_s,llm_c,llm_cost_usd,latency_ms,title
                size_t p = 0; int commas = 0; double cost = 0; std::string title;
                std::vector<std::string> parts;
                for (int k = 0; k < 8; ++k) {
                    const size_t q = line.find(',', p);
                    if (q == std::string::npos) { commas = -1; break; }
                    parts.push_back(line.substr(p, q - p));
                    p = q + 1;
                }
                if (commas == -1 || parts.size() != 8) continue;
                title = line.substr(p);
                cost = std::atof(parts[6].c_str());
                spent += cost;
                done.insert(std::hash<std::string>{}(parts[1] + "|" + title));
            }
        }
    }

    std::vector<size_t> todo;
    for (size_t i = 0; i < rows.size(); ++i)
        if (!done.count(std::hash<std::string>{}(rows[i].symbol + "|" + rows[i].title)))
            todo.push_back(i);

    std::cout << "input " << rows.size() << " headlines | already scored "
              << done.size() << " | to do " << todo.size()
              << " | spent so far $" << std::fixed << std::setprecision(4)
              << spent << " of $" << budget << " budget\n";

    // ---- score ------------------------------------------------------------
    std::ofstream of(out, std::ios::app);
    if (!have_out)
        of << "date,symbol,kw_s,kw_c,llm_s,llm_c,llm_cost_usd,latency_ms,title\n";

    KeywordScorer kw;
    std::atomic<size_t> next{0};
    std::atomic<long>   n_ok{0}, n_err{0};
    std::atomic<bool>   stop{false};
    std::mutex          io_mu;
    double              spent_now = spent;   // guarded by io_mu

    auto worker = [&] {
        OpenRouterScorer llm(key, model);
        while (!stop.load()) {
            const size_t k = next.fetch_add(1);
            if (k >= todo.size()) break;
            const Row& r = rows[todo[k]];
            const Score ks = kw.score(r.title);
            const ScoreDetail d = llm.score_detail(r.title);
            std::lock_guard<std::mutex> lk(io_mu);
            if (!d.error.empty()) {
                ++n_err;
            } else {
                ++n_ok;
                spent_now += d.cost_usd;
                of << r.date << ',' << r.symbol << ','
                   << std::fixed << std::setprecision(2)
                   << ks.sentiment << ',' << ks.confidence << ','
                   << d.score.sentiment << ',' << d.score.confidence << ','
                   << std::setprecision(8) << d.cost_usd << ','
                   << std::setprecision(0) << d.latency_ms << ','
                   << r.title << '\n';
                of.flush();
            }
            const long total = n_ok.load() + n_err.load();
            if (total % 50 == 0)
                std::cout << "  " << total << "/" << todo.size() << " scored, $"
                          << std::setprecision(4) << spent_now << " spent, "
                          << n_err.load() << " errors\n" << std::flush;
            if (spent_now >= budget) {
                std::cout << "BUDGET CAP $" << budget << " reached — stopping.\n";
                stop.store(true);
            }
        }
    };

    std::vector<std::thread> pool;
    for (int t = 0; t < nthreads; ++t) pool.emplace_back(worker);
    for (auto& t : pool) t.join();

    std::cout << "done: " << n_ok.load() << " scored, " << n_err.load()
              << " errors, total spend $" << std::fixed << std::setprecision(4)
              << spent_now << " -> " << out << "\n";
    return 0;
}
