#!/usr/bin/env bash
set -euo pipefail

case "${1:-}" in
    checks)
        packages=(python3 python3-yaml shellcheck)
        ;;
    build)
        packages=(build-essential clang libclang-rt-dev llvm lld git make bison flex
            pkg-config libncurses-dev gzip zstd curl python3)
        ;;
    host)
        packages=(build-essential clang libclang-rt-dev llvm lld git make bison flex
            pkg-config libncurses-dev gzip zstd curl python3 squashfs-tools e2fsprogs
            dosfstools exfatprogs xorriso kmod cpio strace util-linux)
        ;;
    *)
        echo 'Usage: install.sh checks|build|host' >&2
        exit 2
        ;;
esac

if [[ ${RUNNER_ENVIRONMENT:-} == github-hosted && -f /etc/apt/apt-mirrors.txt ]]; then
    printf '%s\n' https://archive.ubuntu.com/ubuntu/ | sudo tee /etc/apt/apt-mirrors.txt >/dev/null
fi
apt_options=(-o Acquire::Retries=2 -o Acquire::http::Timeout=25 -o Acquire::https::Timeout=25)
sudo apt-get update "${apt_options[@]}"
sudo apt-get install "${apt_options[@]}" --yes --no-install-recommends "${packages[@]}"
