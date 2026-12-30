# ReliefNT automation

`build.yml` runs on pushes, pull requests, merge queue checks, manual dispatch,
and Mondays at 04:23 UTC. It runs from a standalone ReliefNT checkout.

| Job | Coverage |
| --- | --- |
| Repository checks | Actions workflows, shell lint, Issue Forms, production source layout, and kernel test ownership |
| Documentation | Chinese, English, and Japanese manuals built with Sphinx 5.3 and 9 |
| Kernel build | Independent `release` and `debug` builds using the locked build inputs |
| Host regressions and ABI | Host suites, host tool tests, ABI layouts, exported UAPI headers, version handling, and Kconfig |

Regular and weekly runs use `test-host-smoke`. Manual runs with the
`full_host` input enabled use `test-host`. The **CI result** check requires all
four jobs to succeed, including both kernel profiles and both Sphinx versions.
Select **CI result** when configuring required branch checks.

Successful builds upload `rntImage`, `kernel.debug`, and `SHA256SUMS` as
`reliefnt-<profile>-<sha>`. Failed builds provide fetch and build logs in
`reliefnt-<profile>-diagnostics`. Host suite logs, the structured results,
and ABI output are available in `reliefnt-host-diagnostics`.

## Reproduce checks locally

Run from the ReliefNT repository root. The dependency scripts use APT. Install
`actionlint` and the packages in `Documentation/requirements.txt` to run the
workflow lint and documentation build locally.

```sh
bash scripts/ci/install.sh checks
actionlint
shellcheck scripts/ci/install.sh
python3 tools/check_github_forms.py
make O=out/ci-tests test-module-layout test-ownership
bash scripts/ci/install.sh host
mkdir -p out/tmp
export TMPDIR="$PWD/out/tmp"
make O=out/ci-tests test-host-smoke
make -j2 -k O=out/ci-tests HOSTCC=clang test-tools test-abi test-header-export test-version test-kconfig
make O=out/ci-docs htmldocs
for profile in release debug; do
    PROFILE="$profile" make O="out/ci-$profile" HOSTCC=clang fetch
    PROFILE="$profile" make -j4 O="out/ci-$profile" HOSTCC=clang all
done
```

Use `make O=out/ci-tests test-host` to run the whole host suite. Test logs and
`results.json` are under `out/ci-tests/host-regressions/`. ReliefOS's automation
consumes the pinned ReliefNT submodule for distribution packaging and full-system
QEMU tests.
