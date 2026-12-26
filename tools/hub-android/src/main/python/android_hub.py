"""Android adapters for the same hub core used on desktop."""

from pathlib import Path

import certifi
from java import jarray, jclass

from home_hub import pairing_fingerprint, prepare_pairing, serve
from hub_certificate import issue_certificate


def run(directory, host, service):
    state = Path(directory)
    pairing = prepare_pairing(state, host, issue_certificate)
    (state / "fingerprint.txt").write_text(pairing_fingerprint(state), encoding="ascii")

    def encode(args, should_stop):
        strings = jarray(jclass("java.lang.String"))(["-ca_file", certifi.where(), *args])
        return service.encode(strings, should_stop)

    serve(state, host, pairing, encode, service.shouldStop)
