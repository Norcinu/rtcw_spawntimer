CC      ?= clang 
CFLAGS  ?= -O2 -Wall -Wextra
PREFIX  ?= /usr/local
BINDIR   = $(DESTDIR)$(PREFIX)/bin
CONFDIR  = $(DESTDIR)$(PREFIX)/share/rtcw_spawntimer

TARGET   = rtcw_spawntimer
SRC      = rtcw_spawntimer.c

.PHONY: all install uninstall clean

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $<

install: $(TARGET)
	install -Dm755 $(TARGET) $(BINDIR)/$(TARGET)
	install -Dm755 run_spawntimer.sh $(BINDIR)/run_spawntimer.sh
	install -Dm644 maps.cfg $(CONFDIR)/maps.cfg

uninstall:
	rm -f $(BINDIR)/$(TARGET) $(BINDIR)/run_spawntimer.sh
	rm -rf $(CONFDIR)

clean:
	rm -f $(TARGET)
