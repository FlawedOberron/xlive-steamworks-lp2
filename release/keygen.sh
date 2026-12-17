#!/bin/sh
# Makes the update signing key (Ed25519), once:
#
#   release/keygen.sh ~/lp2-keys/update-signing.pem
#
# writes the private key there (readable by you only) and its public half into src/core/update_key.h, which you
# commit: builds from then on install only updates signed with this key (core/updatesig.h); release/make.sh signs
# with it (LP2_SIGNING_KEY=<that path>).
#
# Keep the private key OUTSIDE the repository and back it up offline (a password manager, an encrypted USB stick).
# Lost: installed copies can never be auto-updated again (players reinstall by hand). Leaked: whoever has it can
# sign updates every copy accepts; make a new key and ship it in a release by hand.
set -eu
KEY=${1:?usage: release/keygen.sh <private key file, outside the repository>}
REPO=$(cd "$(dirname "$0")/.." && pwd)
mkdir -p "$(dirname "$KEY")"
case "$(cd "$(dirname "$KEY")" && pwd)/" in
	"$REPO"/*) echo "keep the key outside the repository ($REPO)"; exit 1 ;;
esac
[ -e "$KEY" ] && { echo "$KEY already exists: not overwritten"; exit 1; }
umask 077
openssl genpkey -algorithm ed25519 -out "$KEY"
HEX=$(openssl pkey -in "$KEY" -pubout -outform DER | tail -c 32 | od -An -tx1 -v)
{
	echo "// The release key's public half: the self-updater installs only updates signed with its private half"
	echo "// (core/updatesig.cpp). release/keygen.sh writes this file; all zeros = no key, and the build installs no update."
	echo "#pragma once"
	echo
	echo "#include <stdint.h>"
	echo
	echo "static const uint8_t kUpdatePublicKey[32] = {"
	n=0
	line="	"
	for b in $HEX; do
		line="${line}0x$b, "
		n=$((n + 1))
		if [ $((n % 16)) -eq 0 ]; then
			echo "${line% }"
			line="	"
		fi
	done
	echo "};"
} > "$REPO/src/core/update_key.h"
echo "private key: $KEY (back it up offline; never commit it)"
echo "public key written to src/core/update_key.h: commit it, then build releases with LP2_SIGNING_KEY=$KEY release/make.sh"
