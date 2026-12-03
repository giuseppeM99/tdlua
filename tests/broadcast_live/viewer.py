#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Execute the authorized Lua viewer with its private configuration on stdin."""
import json
import os
from pathlib import Path
import sys

if sys.argv[1:] != ["--authorized"]:
    raise SystemExit("authorized runner required")
config = json.load(sys.stdin)
backend = os.environ["TDLUA_I6_BACKEND"]
env = {**os.environ, "I6_AUTHORIZED": "operator-approved", "I6_DB": config["db"], "I6_USER": str(config["user"]),
       "I6_CHAT": str(config["chat"]), "I6_TITLE": config["title"],
       "I6_READY": config["ready"], "I6_CREATED": config["created"]}
lua = {"json": "lua5.2", "native": "lua5.3"}[backend]
os.execvpe(lua, [lua, str(Path(__file__).with_name("viewer.lua"))], env)
