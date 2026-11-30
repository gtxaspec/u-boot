# SPDX-License-Identifier: GPL-2.0+

"""Test the zrt command on a board whose SPI flash holds a Zeratul tag.

This test relies on boardenv_* to describe the tag that is in the flash.
Without this, it is skipped. For example:

env__zrt_tag = {
    # A string that the tag's kernel command line contains.
    'cmdline': 'console=ttyS1,115200n8',
    # Flash offsets of the first slot's kernel and root filesystem, as the
    # tag's boot info gives them.
    'kernel': 0x98000,
    'rootfs': 0x598000,
}
"""

import re
import pytest

@pytest.mark.buildconfigspec('cmd_zrt')
def test_zrt_info(ubman):
    """Check that zrt info shows what the board's tag holds."""

    tag = ubman.config.env.get('env__zrt_tag', None)
    if not tag:
        pytest.skip('No Zeratul tag described')

    output = ubman.run_command('zrt info')
    assert 'tag error' not in output

    cmdline = re.search(r'^cmdline: (.*)$', output, re.M)
    assert cmdline and tag['cmdline'] in cmdline.group(1)

    for name in ('kernel', 'rootfs'):
        extent = re.search(rf'^{name}:\s+0x[0-9a-f]+ @ 0x([0-9a-f]+)$', output,
                           re.M)
        assert extent and int(extent.group(1), 16) == tag[name]

    assert ubman.run_command('echo $?') == '0'
