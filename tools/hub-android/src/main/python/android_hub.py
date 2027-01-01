"""Android adapters for the same hub core used on desktop."""

from pathlib import Path

import certifi
from java import jarray, jclass

from home_hub import prepare_pairing, serve, record_duration
from hub_certificate import issue_certificate


def run(directory, host, service):
    state = Path(directory)
    pairing = prepare_pairing(state, host, issue_certificate)

    def encode(args, should_stop):
        strings = jarray(jclass("java.lang.String"))(["-ca_file", certifi.where(), *args])
        def duration(log):
            record_duration(Path(args[-1]).parent, log)

        success = service.encode(strings, should_stop, duration)
        if not success:
            print("Home hub: Android FFmpeg did not complete the conversion", flush=True)
        return success

    serve(state, host, pairing, encode, service.shouldStop, workers=1)
