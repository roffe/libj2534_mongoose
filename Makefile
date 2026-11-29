CFLAGS ?= -O2 -g -Wall -Wextra
CFLAGS += -fPIC -fvisibility=hidden -pthread
WINCC ?= i686-w64-mingw32-gcc
WIN64CC ?= x86_64-w64-mingw32-gcc
WINFLAGS = -O2 -Wall -Wextra -shared -static -s -pthread -lsetupapi -Wl,--kill-at

libj2534_mongoose.so: mongoose.c j2534.h
	$(CC) $(CFLAGS) -shared -o $@ mongoose.c -pthread

windows: libj2534_mongoose.dll libj2534_mongoose64.dll

libj2534_mongoose.dll: mongoose.c j2534.h
	$(WINCC) -o $@ mongoose.c $(WINFLAGS)

libj2534_mongoose64.dll: mongoose.c j2534.h
	$(WIN64CC) -o $@ mongoose.c $(WINFLAGS)

dist/libj2534_mongoose-setup.exe: libj2534_mongoose.dll libj2534_mongoose64.dll win/libj2534_mongoose.nsi
	mkdir -p dist
	makensis -V2 -DVERSION=$(shell git describe --tags --always --dirty) win/libj2534_mongoose.nsi

dist/mongoose-probe.exe: win/probe.c j2534.h
	mkdir -p dist
	$(WINCC) -O2 -Wall -Wextra -static -s -o $@ win/probe.c -lsetupapi

install: libj2534_mongoose.so
	install -Dm755 libj2534_mongoose.so ~/.passthru/libj2534_mongoose.so
	install -Dm644 mongoose.json ~/.passthru/mongoose.json

clean:
	rm -f libj2534_mongoose.so libj2534_mongoose.dll libj2534_mongoose64.dll
	rm -rf dist

.PHONY: windows install clean
