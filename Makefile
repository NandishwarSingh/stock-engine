CXX      ?= clang++
OPENSSL  ?= /opt/homebrew/opt/openssl@3
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -pthread -Iinclude -Ithird_party_ns \
            -I$(OPENSSL)/include
LDFLAGS  ?= -L$(OPENSSL)/lib -lssl -lcrypto -lcurl

HDRS = $(wildcard include/*.hpp)

all: stock_engine backtest ab_compare score_news nse_probe

# nlohmann/json expects to be included as <nlohmann/json.hpp>
third_party_ns/nlohmann/json.hpp: third_party/json.hpp
	mkdir -p third_party_ns/nlohmann
	cp third_party/json.hpp third_party_ns/nlohmann/json.hpp

stock_engine: src/main.cpp $(HDRS) third_party_ns/nlohmann/json.hpp
	$(CXX) $(CXXFLAGS) src/main.cpp -o $@ $(LDFLAGS)

backtest: src/backtest.cpp include/fees.hpp include/types.hpp
	$(CXX) -std=c++17 -O2 -Wall -Wextra -Iinclude src/backtest.cpp -o $@

ab_compare: src/ab_compare.cpp $(HDRS) third_party_ns/nlohmann/json.hpp
	$(CXX) $(CXXFLAGS) src/ab_compare.cpp -o $@ $(LDFLAGS)

score_news: src/score_news.cpp $(HDRS) third_party_ns/nlohmann/json.hpp
	$(CXX) $(CXXFLAGS) src/score_news.cpp -o $@ $(LDFLAGS)

nse_probe: src/nse_probe.cpp $(HDRS) third_party_ns/nlohmann/json.hpp
	$(CXX) $(CXXFLAGS) src/nse_probe.cpp -o $@ $(LDFLAGS)

run: stock_engine
	./stock_engine

sim: stock_engine
	./stock_engine --sim

bt: backtest
	./backtest

clean:
	rm -f stock_engine backtest
	rm -rf third_party_ns

.PHONY: all run sim bt clean
