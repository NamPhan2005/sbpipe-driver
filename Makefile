.PHONY: all driver buggy tests test buggy-demo clean

all: driver tests

driver:
	$(MAKE) -C driver

buggy:
	$(MAKE) -C driver buggy

tests:
	$(MAKE) -C tests

test:
	sudo ./scripts/run_all_tests.sh

buggy-demo:
	sudo ./scripts/run_buggy_demo.sh

clean:
	$(MAKE) -C driver clean
	$(MAKE) -C tests clean