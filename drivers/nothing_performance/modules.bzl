def register_modules(registry):
    registry.register(
        name = "drivers/nothing_performance/nothing_performance",
        out = "nothing_performance.ko",
        config = "CONFIG_NOTHING_PERFORMANCE_FEATURE",
        srcs = [
            "drivers/nothing_performance/nt_performance_common.c",
            "drivers/nothing_performance/nothing_named_thread_affinity.c",
            "drivers/nothing_performance/nothing_named_thread_affinity.h",
            "drivers/nothing_performance/nt_performance_common.h",
            "drivers/nothing_performance/nt_performance_print.h",
            "drivers/nothing_performance/nt_performance_proc.h",
        ],
    )
