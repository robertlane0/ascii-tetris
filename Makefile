CC ?= cc
CFLAGS ?= -O2
WARNFLAGS = -std=c89 -pedantic -Wall -Wextra -Werror
CPPFLAGS ?=
LDFLAGS ?=
LDLIBS ?=
TARGET = at

.PHONY: all clean test

all: $(TARGET)

$(TARGET): at.c
	$(CC) $(CPPFLAGS) $(WARNFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

test: $(TARGET)
	./$(TARGET) --self-test

clean:
	rm -f $(TARGET)
