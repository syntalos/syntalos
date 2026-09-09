# Weft protocol codec (vendored copy)

These files are a verbatim copy of `protocol/` from the Weft firmware repository,
<https://github.com/syntalos/weft>, which is the canonical source. Do not edit them here;
change them in the firmware repository and copy them over. The firmware and this module
must agree on `WEFT_PROTO_VERSION_MAJOR`; the module refuses to talk to a board that
reports a different major version.
