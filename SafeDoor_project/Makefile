CC := gcc
CFLAGS := -std=c11 -Wall -Wextra -Wpedantic -O2 -pthread
PKGS := libgpiod libcurl json-c
CPPFLAGS := $(shell pkg-config --cflags $(PKGS))
LDLIBS := $(shell pkg-config --libs $(PKGS)) -lm -pthread

TARGET := safedoor
SOURCES := main.c ipc.c sensor.c button.c sensor_process.c decision_process.c logger.c logger_process.c vision_process.c telegram.c face_register.c alert_workers.c phone_commands.c
OBJECTS := $(SOURCES:.c=.o)

.PHONY: all clean check

all: $(TARGET)

$(TARGET): $(OBJECTS)
	$(CC) $(CFLAGS) $(OBJECTS) -o $@ $(LDLIBS)

# -MMD -MP: also rebuild a .o when a header it includes (config.h, ...) changes
%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJECTS:.o=.d)

check:
	@echo "GCC: $$($(CC) --version | head -n 1)"
	@echo "libgpiod: $$(pkg-config --modversion libgpiod)"
	@echo "libcurl: $$(pkg-config --modversion libcurl)"
	@echo "json-c: $$(pkg-config --modversion json-c)"

clean:
	rm -f $(OBJECTS) $(OBJECTS:.o=.d) $(TARGET)
