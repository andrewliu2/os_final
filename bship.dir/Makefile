# The Battleship disk: /sbin/init (src/launch.c) picks the role from the MAC
# and runs /bin/battleship (user/battleship). Both binaries are committed,
# like every test's init; run make -C bship.dir after changing either.
USER_DIR := ../user
include $(USER_DIR)/test.mk

all: bin/battleship

bin/battleship: FORCE
	$(MAKE) -C $(USER_DIR)/battleship
	mkdir -p bin
	cp $(USER_DIR)/battleship/battleship bin/battleship

FORCE:
.PHONY: FORCE
