CFLAGS ?= -O2 -g -Wall -Wextra
CFLAGS += -fPIC -fvisibility=hidden -pthread

libj2534_mongoose.so: mongoose.c j2534.h
	$(CC) $(CFLAGS) -shared -o $@ mongoose.c -pthread

install: libj2534_mongoose.so
	install -Dm755 libj2534_mongoose.so ~/.passthru/libj2534_mongoose.so
	install -Dm644 mongoose.json ~/.passthru/mongoose.json

clean:
	rm -f libj2534_mongoose.so
