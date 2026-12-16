#!/bin/sh
# `log -- <pathspec>` against git: the same 120 commits (edits, deletes,
# mode changes, a file becoming a directory) in both, then the commit
# subjects each pathspec selects must agree.
#
#   sh tests/log_compat.sh path/to/gyt
set -e
export GYT_AUTHOR_NAME=a GYT_AUTHOR_EMAIL=a@x GYT_COMMITTER_NAME=a GYT_COMMITTER_EMAIL=a@x GYT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
G=$(cd "$(dirname "$1")" && pwd)/$(basename "$1"); D=$(mktemp -d "${TMPDIR:-/tmp}/gyt-logcompat.XXXXXX"); trap 'rm -rf "$D"' EXIT; mkdir -p $D/g $D/G
cd $D/g; $G init -q; cd $D/G; git init -q -b master; git config user.name a; git config user.email a@x
i=0
while [ $i -lt 120 ]; do
  r=$(( (i * 7919) % 13 ))
  for d in g G; do cd $D/$d
    case $r in
      0|1|2) mkdir -p a/b; echo $i >> a/b/f$((i%3)) ;;
      3|4) mkdir -p a; echo $i >> a.txt ;;
      5) mkdir -p c; echo $i >> c/x ;;
      6) rm -rf c ;;
      7) echo $i >> top ;;
      8) mkdir -p a/b; echo $i > a/b/new$i ;;
      9) [ -f top ] && chmod +x top || echo $i > top ;;
      10) mkdir -p a; echo $i >> a/z ;;
      11) rm -f a.txt; mkdir -p a.txt.d; echo $i >> a.txt.d/q ;;
      12) echo $i >> c2 ;;
    esac
    if [ $d = g ]; then $G add -A; $G commit -qm "c$i" --allow-empty; else git add -A; git commit -qm "c$i" --allow-empty; fi
  done
  i=$((i+1))
done
fail=0
for p in a a/b a/b/f1 a.txt c top a/z 'a/*' '*.txt' c2 nothing; do
  x=$(cd $D/g && $G log --oneline -- "$p" 2>/dev/null | cut -d" " -f2- | tr '\n' ' ')
  y=$(cd $D/G && git log --oneline -- "$p" 2>/dev/null | cut -d" " -f2- | tr '\n' ' ')
  [ "$x" = "$y" ] && echo "ok $p" || { echo "DIFF $p"; echo " gyt: $x" | cut -c1-200; echo " git: $y" | cut -c1-200; fail=1; }
done
exit $fail
