CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -Wall -Wextra

webemb-bundler: bundler.cpp format.hpp runtime.cpp
	(printf 'R"WEBEMB('; cat format.hpp; printf ')WEBEMB"') > embedded_format.inc
	(printf 'R"WEBEMB('; cat runtime.cpp; printf ')WEBEMB"') > embedded_runtime.inc
	$(CXX) $(CXXFLAGS) -o $@ bundler.cpp

clean:
	rm -f webemb-bundler embedded_*.inc
