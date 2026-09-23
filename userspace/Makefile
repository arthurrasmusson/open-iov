# GSP vGPU-IO Userspace Makefile

SUBDIRS = lib examples

all:
	for dir in $(SUBDIRS); do \
		$(MAKE) -C $$dir || exit 1; \
	done

clean:
	for dir in $(SUBDIRS); do \
		$(MAKE) -C $$dir clean; \
	done

install:
	for dir in $(SUBDIRS); do \
		$(MAKE) -C $$dir install || exit 1; \
	done

uninstall:
	for dir in $(SUBDIRS); do \
		$(MAKE) -C $$dir uninstall; \
	done

.PHONY: all clean install uninstall $(SUBDIRS)