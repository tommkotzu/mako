# AUR package

`mako-files-git/PKGBUILD` builds Mako from the `ff/split-panes` branch.
To try it before it is on the AUR:

```sh
git clone https://github.com/tommkotzu/mako.git
cd mako/packaging/aur/mako-files-git
makepkg -si
```

To publish it, push `PKGBUILD` plus a `.SRCINFO`
(`makepkg --printsrcinfo > .SRCINFO`) to `ssh://aur@aur.archlinux.org/mako-files-git.git`.
