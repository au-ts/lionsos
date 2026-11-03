# Copyright 2026, UNSW
# SPDX-License-Identifier: BSD-2-Clause
AP_CONTROL_AGENT_VERSION = local
AP_CONTROL_AGENT_SITE = /config/ap-control-agent
AP_CONTROL_AGENT_SITE_METHOD = local

define AP_CONTROL_AGENT_BUILD_CMDS
	$(TARGET_CC) $(TARGET_CFLAGS) -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror \
		$(TARGET_LDFLAGS) -I$(@D)/include -I$(@D) -o $(@D)/ap-control-agent \
		$(@D)/ap_control_agent.c $(@D)/ap_protocol.c $(@D)/ap_radio.c
endef

define AP_CONTROL_AGENT_INSTALL_TARGET_CMDS
	$(INSTALL) -D -m 0755 $(@D)/ap-control-agent $(TARGET_DIR)/usr/sbin/ap-control-agent
endef

$(eval $(generic-package))
