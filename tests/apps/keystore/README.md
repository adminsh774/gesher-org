# Signed AndroidKeyStore fixture

`KeySpecActivity` runs `KeySpecCases`: AES and HMAC generation, imports and
authorization checks, usage counts, user-authentication refusals, StrongBox refusal,
and RSA and EC signing, OAEP decryption, key agreement and validity checks against the `AndroidKeyStore` provider. Each case
prints `S04 <case> PASS|FAIL`, then `S04 <passed>/<total> checks passed`.

Build it with an Android SDK (`bash tests/apps/keystore/build.sh <output> --framework-res
<android.jar> --framework-classes <android.jar>`) or, as CI does, with the framework
build's resources and classes.

## In CI

The framework job builds and signs it; the package job runs `run-windows.ps1` against a
copy of the installed runtime and requires every case to pass. No CI job runs it on
Android: on a device, install it, launch `com.gesher.keystore` and read the `S04` lines
from logcat (`System.out`).

The provider's host contracts are in `tools/test_android_keystore.py` (docs/keystore.md).
