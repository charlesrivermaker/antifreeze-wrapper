"""Anti-freeze and destratify wrapper for an AUX mini-split climate (see climate.py)."""

import esphome.codegen as cg

CODEOWNERS = []
AUTO_LOAD = ["number", "switch", "binary_sensor", "sensor"]

antifreeze_wrapper_ns = cg.esphome_ns.namespace("antifreeze_wrapper")
