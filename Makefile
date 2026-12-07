.PHONY: check firmware preview

check:
	firmware/tests/run-host.sh
	python3 preview/check-embedded.py

firmware:
	cd firmware && idf.py build

preview:
	DISPLAY_FRAMES_DIR="$(CURDIR)/preview/frames" firmware/tests/run-host.sh
