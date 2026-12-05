CC      = gcc
CFLAGS  = -Wall -Wextra
TARGET  = ocsh

# make : version complete avec readline (historique, fleches, completion Tab)
all: $(TARGET)

$(TARGET): ocsh.c
	$(CC) $(CFLAGS) -DUSE_READLINE -o $(TARGET) ocsh.c -lreadline
	@echo "ocsh compile avec readline"

# make simple : sans readline
simple: ocsh.c
	$(CC) $(CFLAGS) -o $(TARGET) ocsh.c
	@echo "ocsh compile sans readline"

clean:
	rm -f $(TARGET)

.PHONY: all simple clean
