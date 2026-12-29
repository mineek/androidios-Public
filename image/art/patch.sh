#!/bin/sh
# patch.sh: save the changes made in build/src/art and build/src/vixl as patches, which fetch.sh applies
cd "$(dirname "$0")/../../build/src"
for r in art vixl; do git -C $r add -AN . && git -C $r diff > ../../image/art/$r.patch; done
