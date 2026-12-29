#!/bin/sh
# contexts.sh LOG: from the log of a first boot, the libraries that Android loads apps with, where our compiled code
# was made for others. Adds them to contexts.txt, which aot.guest.sh reads: code compiled for another context is not used.
cd "$(dirname "$0")"; touch contexts.txt
{
    grep -a 'kOatContextOutOfDate' "$1" | sed -n 's/.*(\(\/[^)]*\.odex\)) is .*The expected context is \(.*\)$/\1 \2/p' | sed 's/\*[0-9]*//g'
    cat contexts.txt
} | awk '!seen[$1]++' | sort > contexts.new && mv contexts.new contexts.txt; wc -l contexts.txt
