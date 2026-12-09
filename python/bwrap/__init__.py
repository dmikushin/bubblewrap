"""Python bindings for libbwrap.

A sandbox is described with an Options object and started in the background
with spawn(), run_script() or docker_image(); interactive() starts one whose
init process is an SSH server. Nothing here waits unless you ask it to.
"""

import os

from . import _bwrap
from ._bwrap import *  # noqa: F401,F403
from ._bwrap import Options, Sandbox  # noqa: F401

# The programs this package ships next to the extension: the SSH init of an
# interactive sandbox, dropbearkey and the Docker broker.
_bwrap._set_helper_dir(os.path.join(os.path.dirname(__file__), "libexec"))
