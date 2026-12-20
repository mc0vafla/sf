CC      := cc
CFLAGS  := -Wall -Wextra -Wpedantic -O2 -std=c11
TARGET  := sf
SRC     := main.c

PREFIX  ?= /usr/local

.PHONY: all clean install

all: $(TARGET)

$(TARGET): $(SRC)
	$(CC) $(CFLAGS) -o $@ $<

install: $(TARGET)
	install -Dm755 $(TARGET) $(DESTDIR)$(PREFIX)/bin/$(TARGET)

clean:
	rm -f $(TARGET)
