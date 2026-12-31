# BearSSL verification subset

These unmodified sources come from [BearSSL 0.6](https://bearssl.org/bearssl-0.6.tar.gz).
The source archive has SHA-256 digest
`6705bba1714961b41a728dfc5debbe348d2966c117649392f8c8139efc83ff14`.
See [the upstream license](LICENSE.txt).

The krnl build uses the portable i31 prime-curve implementation and raw
ECDSA verifier for P-384 certificate issuers. The C sources are limited
to the verifier and its dependencies. The public headers are included
because the internal header includes the umbrella header.
