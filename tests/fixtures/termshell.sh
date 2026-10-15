#!/bin/bash
# The shell that runs inside the terminal, and writes down what arrives.
#

out=/run/termshell.log

# The file is written one line at a time and read by the session with the
# shell's own `read`, for the reason every dump in this tree gives: `cat` copies
: > "$out" || exit 1

if ! IFS= read -rn1 char; then
    echo "failed" >> "$out"
    exit 1
fi
echo "char $char" >> "$out"

# How long a gap ends the reading. Longer than the delay between two presses a
# held key produces -- weston's default is forty a second, so twenty-five
while IFS= read -rn1 -t 2 char; do
    echo "char $char" >> "$out"
done
echo "quiet" >> "$out"

# And then it goes on reading with no timeout at all, which is a way of waiting
# rather than a way of reading: nothing will come, because the key has gone up
while IFS= read -rn1 char; do
    echo "char $char" >> "$out"
done
