#!/bin/bash
# Prints "<md5 of the sorted per-file md5 list of every file under $1> <short hostname> <file count>".
# Run per node through the Copper view and once on Lustre: equal digests = identical tree contents.
cd "$1" || exit 1
find . -type f | LC_ALL=C sort > /tmp/tree_md5.$$ || exit 1
d=$(xargs -d '\n' md5sum < /tmp/tree_md5.$$ | md5sum | cut -d' ' -f1)
echo "$d $(hostname -s) $(wc -l < /tmp/tree_md5.$$)"
rm -f /tmp/tree_md5.$$
