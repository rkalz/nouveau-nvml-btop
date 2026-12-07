CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Werror
LDFLAGS ?=

LIBDIR   = /usr/local/lib/nouveau-nvml
SBINDIR  = /usr/local/sbin
BINDIR   = /usr/local/bin
UNITDIR  = /etc/systemd/system

.PHONY: all clean install uninstall

all: nouveau-nvml-daemon libnvidia-ml.so.1

nouveau-nvml-daemon: nouveau-nvml-daemon.c shared_metrics.h
	$(CC) $(CFLAGS) -o $@ nouveau-nvml-daemon.c $(LDFLAGS)

libnvidia-ml.so.1: libnvidia_ml_shim.c shared_metrics.h
	$(CC) $(CFLAGS) -fPIC -shared -pthread -Wl,-soname,libnvidia-ml.so.1 -o $@ libnvidia_ml_shim.c $(LDFLAGS)

install: all
	install -d -m 0755 $(DESTDIR)$(SBINDIR) $(DESTDIR)$(LIBDIR) $(DESTDIR)$(BINDIR) $(DESTDIR)$(UNITDIR)
	install -m 0755 nouveau-nvml-daemon $(DESTDIR)$(SBINDIR)/nouveau-nvml-daemon
	install -m 0755 libnvidia-ml.so.1 $(DESTDIR)$(LIBDIR)/libnvidia-ml.so.1
	ln -sf libnvidia-ml.so.1 $(DESTDIR)$(LIBDIR)/libnvidia-ml.so
	install -m 0755 btop-wrapper.sh $(DESTDIR)$(BINDIR)/btop
	install -m 0644 nouveau-nvml-daemon.service $(DESTDIR)$(UNITDIR)/nouveau-nvml-daemon.service

uninstall:
	-systemctl disable --now nouveau-nvml-daemon.service 2>/dev/null || true
	rm -f $(DESTDIR)$(UNITDIR)/nouveau-nvml-daemon.service
	rm -f $(DESTDIR)$(BINDIR)/btop
	rm -f $(DESTDIR)$(LIBDIR)/libnvidia-ml.so $(DESTDIR)$(LIBDIR)/libnvidia-ml.so.1
	-rmdir $(DESTDIR)$(LIBDIR) 2>/dev/null || true
	rm -f $(DESTDIR)$(SBINDIR)/nouveau-nvml-daemon
	-systemctl daemon-reload 2>/dev/null || true

clean:
	rm -f nouveau-nvml-daemon libnvidia-ml.so.1
