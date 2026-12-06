CXX ?= g++
CXXFLAGS ?= -O2 -g -Wall -Wextra -std=c++17
.PHONY: check check-experiments clean
check: dual_versioning
	./dual_versioning
dual_versioning: dual_versioning.cpp ../template/tm.cpp ../include/tm.hpp
	$(CXX) $(CXXFLAGS) -I../include -pthread $< -o $@
check-experiments: dual_versioning-1 dual_versioning-2 dual_versioning-3 dual_versioning-4
	timeout 120 ./dual_versioning-1
	timeout 120 ./dual_versioning-2
	timeout 120 ./dual_versioning-3
	timeout 120 ./dual_versioning-4
dual_versioning-%: dual_versioning.cpp ../template/tm.cpp ../include/tm.hpp
	$(CXX) $(CXXFLAGS) -DSTM_EXPERIMENT=$* -I../include -pthread $< -o $@
clean:
	rm -f dual_versioning dual_versioning-1 dual_versioning-2 dual_versioning-3 dual_versioning-4
