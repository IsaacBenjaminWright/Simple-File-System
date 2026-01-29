CC=gcc
CFLAGS=-Wall -std=c18 -g

all: diskinfo disklist diskget diskput

diskinfo: sfs.c
	$(CC) $(CFLAGS) -DDISKINFO -o diskinfo sfs.c

disklist: sfs.c
	$(CC) $(CFLAGS) -DDISKLIST -o disklist sfs.c

diskget: sfs.c
	$(CC) $(CFLAGS) -DDISKGET -o diskget sfs.c

diskput: sfs.c
	$(CC) $(CFLAGS) -DDISKPUT -o diskput sfs.c

clean:
	rm -f diskinfo disklist diskget diskput

.PHONY: all clean