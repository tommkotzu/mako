#!/bin/bash
# Publishes the Flatpak last built by tools/make-flatpak.sh to the Flatpak
# repository at https://tommkotzu.github.io/mako-flatpak/ (the GitHub
# repository tommkotzu/mako-flatpak, served by GitHub Pages). Installs made
# from mako.flatpakref there get new versions through GNOME Software, KDE
# Discover or `flatpak update`.
# usage: tools/publish-flatpak.sh   (after tools/make-flatpak.sh)
# The signing key lives in ~/.config/mako-flatpak/gnupg (backup next to it);
# its public half is data/flatpak/mako-flatpak.gpg. The repository keeps the
# newest two versions, in a single commit, so it never grows. ostree comes
# from the org.flatpak.Builder Flatpak.
set -euo pipefail
REPO=tommkotzu/mako-flatpak
URL=https://tommkotzu.github.io/mako-flatpak
APP=io.github.tommkotzu.Mako
export GNUPGHOME=${MAKO_FLATPAK_GNUPG:-$HOME/.config/mako-flatpak/gnupg}
SRC=$(git rev-parse --show-toplevel)
KEY=$SRC/data/flatpak/mako-flatpak.gpg
FPR=$(gpg --with-colons --show-keys "$KEY" | awk -F: '/^fpr/{print $10; exit}')
[ -d "$SRC/_flatpak/repo" ] || { echo "run tools/make-flatpak.sh first" >&2; exit 1; }
WORK=$(mktemp -d "$SRC/_flatpak/publish.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
cd "$WORK"

git clone -q --depth 1 "https://github.com/$REPO.git" site 2>/dev/null || mkdir site
rm -rf site/.git
# git keeps no empty folders, and ostree needs these.
[ -f site/repo/config ] && mkdir -p site/repo/{refs/heads,refs/mirrors,refs/remotes,objects,tmp,extensions,state}

flatpak run --filesystem="$SRC" --filesystem="$GNUPGHOME" --env=GNUPGHOME="$GNUPGHOME" \
    --command=bash org.flatpak.Builder -euo pipefail -c '
  cd "$1"
  [ -f site/repo/config ] || ostree init --mode=archive-z2 --repo=site/repo
  flatpak build-commit-from --src-repo="$2/_flatpak/repo" --gpg-sign="$3" \
      --no-update-summary site/repo \
      app/'$APP'/x86_64/stable runtime/'$APP'.Locale/x86_64/stable
  flatpak build-update-repo --title=Mako --default-branch=stable \
      --gpg-sign="$3" --generate-static-deltas --prune --prune-depth=1 site/repo
  # The agent signing started would keep the sandbox open.
  gpgconf --kill gpg-agent
' _ "$WORK" "$SRC" "$FPR"

B64=$(base64 -w0 "$KEY")
cat > site/mako.flatpakref <<R
[Flatpak Ref]
Title=Mako
Name=$APP
Branch=stable
Url=$URL/repo/
SuggestRemoteName=mako
Homepage=https://tommkotzu.github.io/mako/
Icon=https://tommkotzu.github.io/mako/media/mako.png
RuntimeRepo=https://dl.flathub.org/repo/flathub.flatpakrepo
IsRuntime=false
GPGKey=$B64
R
cat > site/mako.flatpakrepo <<R
[Flatpak Repo]
Title=Mako
Url=$URL/repo/
Homepage=https://tommkotzu.github.io/mako/
Comment=Mako, a keyboard-first file manager
GPGKey=$B64
R
cat > site/index.html <<'H'
<!DOCTYPE html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>Mako Flatpak repository</title>
<body style="font:16px/1.5 system-ui,sans-serif;max-width:640px;margin:48px auto;padding:0 20px">
<h1>Mako Flatpak repository</h1>
<p><a href="mako.flatpakref">Install Mako</a> (opens in GNOME Software or KDE Discover), or in a terminal:</p>
<pre>flatpak install --user https://tommkotzu.github.io/mako-flatpak/mako.flatpakref</pre>
<p>New versions arrive with your other updates. More about Mako: <a href="https://tommkotzu.github.io/mako/">tommkotzu.github.io/mako</a>.</p>
</body></html>
H
touch site/.nojekyll

cd site
git init -q -b main
git add -A
git -c user.name=tommkotzu -c user.email=tommkotzu@users.noreply.github.com \
    commit -q -m "Mako Flatpak repository"
gh repo view "$REPO" >/dev/null 2>&1 || gh repo create "$REPO" --public \
    --description "Flatpak repository for Mako (https://github.com/tommkotzu/mako)" >/dev/null
git push -q -f "https://github.com/$REPO.git" main
gh api -X POST "repos/$REPO/pages" -f "source[branch]=main" -f "source[path]=/" >/dev/null 2>&1 || true
echo "published to $URL/mako.flatpakref"
