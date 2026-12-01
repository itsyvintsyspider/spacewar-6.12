def register_modules(registry):
    registry.register(
        name = "drivers/nothing_stability/nothing_bootloader_log",
        out = "nothing_bootloader_log.ko",
        config = "CONFIG_NOTHING_BOOTLOADER_LOG",
        srcs = [
            "drivers/nothing_stability/nothing_bootloader_log.c",
        ],
    )
    registry.register(
        name = "drivers/nothing_stability/nothing_task_info",
        out = "nothing_task_info.ko",
        config = "CONFIG_NOTHING_TASK_INFO",
        srcs = [
            "drivers/nothing_stability/nothing_task_info.c",
        ],
    )
    registry.register(
        name = "drivers/nothing_stability/nothing_error_report",
        out = "nothing_error_report.ko",
        config = "CONFIG_NOTHING_ERROR_REPORT",
        srcs = [
            "drivers/nothing_stability/nothing_error_report.c",
            "drivers/nothing_stability/include/linux/nt_error_report.h",
        ],
        includes = ["drivers/nothing_stability/include"],
    )
    registry.register(
        name = "drivers/nothing_stability/nothing_task_meminfo",
        out = "nothing_task_meminfo.ko",
        config = "CONFIG_NOTHING_TASK_MEMINFO",
        srcs = [
            "drivers/nothing_stability/nothing_task_meminfo.c",
        ],
    )
    registry.register(
        name = "drivers/nothing_stability/nothing_value_check",
        out = "nothing_value_check.ko",
        config = "CONFIG_NOTHING_TASK_MEMINFO",
        srcs = [
            "drivers/nothing_stability/nothing_value_check.c",
        ],
    )
    registry.register(
        name = "drivers/nothing_stability/nothing_task_io",
        out = "nothing_task_io.ko",
        config = "CONFIG_NOTHING_TASK_MEMINFO",
        srcs = [
            "drivers/nothing_stability/nothing_task_io.c",
        ],
    )
