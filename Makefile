PREFIX = /home/yeyito/.local

CC = cc
CFLAGS = -Wall -Wextra -O2
INCS = $(shell pkg-config --cflags xft fontconfig x11)
LIBS = $(shell pkg-config --libs xft fontconfig x11)

SRC = notify.c
OBJ = $(SRC:.c=.o)
BIN = notify-send

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) -o $@ $(OBJ) $(LIBS)

%.o: %.c config.h
	$(CC) $(CFLAGS) $(INCS) -c $<

install: $(BIN)
	mkdir -p $(PREFIX)/bin
	cp -f $(BIN) $(PREFIX)/bin/
	chmod 755 $(PREFIX)/bin/$(BIN)

uninstall:
	rm -f $(PREFIX)/bin/$(BIN)

clean:
	rm -f $(OBJ) $(BIN)

.PHONY: all install uninstall clean
