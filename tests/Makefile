CXX ?= g++
CXXFLAGS ?= -O2 -g -Wall -Wextra -std=c++17
.PHONY: check clean
check: dual_versioning
	./dual_versioning
dual_versioning: dual_versioning.cpp ../template/tm.cpp ../include/tm.hpp
	$(CXX) $(CXXFLAGS) -I../include -pthread $< -o $@
clean:
	rm -f dual_versioning
