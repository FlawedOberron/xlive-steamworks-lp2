#!/bin/sh
# Make a test release, so the tag baked into xlive.dll (XLS_RELEASE_TAG, what the self-updater compares with
# GitHub's latest release) always matches the release it ships in.
#
#   release/make.sh                      build dist/lp2-recolonised-test.zip (Steam) and -retail.zip with the next tag
#   release/make.sh --publish NOTES.md   ...and create the GitHub release (clean, pushed tree only)
#
# Next tag: test-YYYY-MM-DD, then test-YYYY-MM-DDb, c, ... for more releases the same day.
# BUILD (default ../lp2-build/mingw next to the repo) is the configured CMake build folder.
set -eu
REPO=$(cd "$(dirname "$0")/.." && pwd)
BUILD=${BUILD:-$REPO/../lp2-build/mingw}
GH_REPO=FlawedOberron/xlive-steamworks-lp2
PUBLISH=
if [ "${1:-}" = "--publish" ]; then
	PUBLISH=${2:?release notes file}
	[ -f "$PUBLISH" ] || { echo "no notes file $PUBLISH"; exit 1; }
	if [ -n "$(git -C "$REPO" status --porcelain --untracked-files=no)" ] || [ -n "$(git -C "$REPO" log '@{u}..' --oneline)" ]; then
		echo "commit and push first: the release tags the pushed branch"; exit 1
	fi
fi

DATE=$(date +%F)
TAGS=$(gh release list -R "$GH_REPO" -L 100 --json tagName -q '.[].tagName')
TAG=test-$DATE
for s in b c d e f g h i j k l m n o p; do
	echo "$TAGS" | grep -qx "$TAG" || break
	TAG=test-$DATE$s
done
echo "$TAGS" | grep -qx "$TAG" && { echo "out of tags for $DATE"; exit 1; }

cmake -S "$REPO" -B "$BUILD" -DXLS_RELEASE_TAG="$TAG" >/dev/null
cmake --build "$BUILD" -j16
grep -aq "xls-release-tag:$TAG" "$REPO/bin/xlive.dll" || { echo "xlive.dll doesn't carry $TAG"; exit 1; }
grep -aq "xls-helper-tag:$TAG" "$REPO/bin/xlive_relay.exe" || { echo "xlive_relay.exe doesn't carry $TAG"; exit 1; }

OUT=$REPO/dist
STAGE=$OUT/stage
rm -rf "$STAGE" && mkdir -p "$STAGE"
# Two zips that install by unzipping into the game folder: the Steam copy (app 45750) and the retail DVD
# (Spacewar 480: steam_appid.txt and the json's app_id). The updater takes lp2-recolonised-test.zip.
STEAM_ZIP=lp2-recolonised-test.zip
RETAIL_ZIP=lp2-recolonised-test-retail.zip
cp "$REPO/bin/xlive.dll" "$REPO/bin/xlive_relay.exe" "$REPO/bin/steam_api.dll" "$REPO/release/xlive_steamworks.json" "$STAGE/"
sed "s/@DATE@/${TAG#test-}/" "$REPO/release/README-steam.txt" > "$STAGE/README.txt"
rm -f "$OUT/$STEAM_ZIP" "$OUT/$RETAIL_ZIP"
(cd "$STAGE" && zip -q9 "$OUT/$STEAM_ZIP" README.txt steam_api.dll xlive.dll xlive_relay.exe xlive_steamworks.json)
sed "s/@DATE@/${TAG#test-}/" "$REPO/release/README-retail.txt" > "$STAGE/README.txt"
sed 's/"app_id": 45750/"app_id": 480/' "$REPO/release/xlive_steamworks.json" > "$STAGE/xlive_steamworks.json"
grep -q '"app_id": 480' "$STAGE/xlive_steamworks.json" || { echo "retail json: app_id not set"; exit 1; }
printf '480' > "$STAGE/steam_appid.txt"
(cd "$STAGE" && zip -q9 "$OUT/$RETAIL_ZIP" README.txt steam_api.dll steam_appid.txt xlive.dll xlive_relay.exe xlive_steamworks.json)
rm -rf "$STAGE"
echo "$TAG -> $OUT/$STEAM_ZIP, $OUT/$RETAIL_ZIP"

if [ -n "$PUBLISH" ]; then
	gh release create "$TAG" "$OUT/$STEAM_ZIP" "$OUT/$RETAIL_ZIP" -R "$GH_REPO" --target "$(git -C "$REPO" rev-parse HEAD)" \
		--title "Lost Planet 2 (Recolonised) test build ${TAG#test-}" --notes-file "$PUBLISH" --latest
fi
