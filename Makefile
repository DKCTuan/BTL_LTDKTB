all:
	$(MAKE) -C driver
	$(MAKE) -C tests

test: all
	sudo ./run_tests.sh

clean:
	$(MAKE) -C driver clean
	$(MAKE) -C tests clean

.PHONY: all test clean
