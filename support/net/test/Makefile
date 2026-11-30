# Host test of the generic bridge against a mmap'd file: make, then ./test_generic_net
CXX ?= g++
WIN ?= gn_window.bin

test_generic_net: test_generic_net.cpp ../generic_net.cpp ../generic_net.h
	$(CXX) -O1 -g -Wall -Wextra -fsanitize=address,undefined -o $@ test_generic_net.cpp ../generic_net.cpp

run: test_generic_net
	./test_generic_net $(WIN)

clean:
	rm -f test_generic_net

.PHONY: run clean
