CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -Werror
GLSLANG ?= glslangValidator
BUILD   := build

TARGETS := \
	$(BUILD)/rt_scene_probe \
	$(BUILD)/rt_scene.comp.spv \
	$(BUILD)/stability_probe \
	$(BUILD)/resize_oldswapchain_probe

.PHONY: all clean

all: $(TARGETS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/rt_scene.comp.spv: probes/shaders/rt_scene.comp | $(BUILD)
	$(GLSLANG) -V --target-env vulkan1.3 $< -o $@

$(BUILD)/rt_scene_probe: probes/rt_scene_probe.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@ -lvulkan -lm

$(BUILD)/stability_probe: probes/stability_probe.c | $(BUILD)
	$(CC) -O2 -Wall -Wextra $< -o $@ -lvulkan -lxcb -lm

$(BUILD)/resize_oldswapchain_probe: probes/resize_oldswapchain_probe.c | $(BUILD)
	$(CC) -O2 -Wall -Wextra $< -o $@ -lvulkan -lxcb -lm

clean:
	rm -rf $(BUILD)
