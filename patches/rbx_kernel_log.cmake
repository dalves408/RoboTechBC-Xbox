# Robotech: the kernel's log goes into the run log (src/kernel/kernel_thunks.c), without modifying the toolkit.
#
# xbox_kernel_init opened xbox_kernel.log in the game's folder and sent every kernel line there instead of stderr.
# RecompLauncher attaches the newest .log in the logs folder or the game's folder to a player's crash report, and
# that file is what it found: the kernel's startup and exit lines and nothing from play. The kernel now writes to
# stderr like the rest of the game, so its lines land in logs\run_<date>_<time>.log in order with everything else.
# RECOMP_KERNEL_LOG_FILE=1 brings the separate xbox_kernel.log back for debugging.
if(WIN32)
    set(_rbx_klog_input "${XBOXRECOMP_DIR}/src/kernel/kernel_thunks.c")
    set(_rbx_klog_output "${CMAKE_CURRENT_BINARY_DIR}/rbx_kernel_thunks.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rbx_klog_input}")
    file(READ "${_rbx_klog_input}" _rbx_klog)

    set(_before [=[    g_log_file = fopen("xbox_kernel.log", "w");]=])
    set(_after [=[    {   /* Robotech: into stderr, the run log, unless RECOMP_KERNEL_LOG_FILE=1 (patches/rbx_kernel_log.cmake) */
        const char *rbx_sep = getenv("RECOMP_KERNEL_LOG_FILE");
        g_log_file = (rbx_sep && rbx_sep[0] == '1') ? fopen("xbox_kernel.log", "w") : NULL;
    }]=])
    string(FIND "${_rbx_klog}" "${_before}" _at)
    if(_at EQUAL -1)
        message(FATAL_ERROR "XboxRecomp kernel log changed. Review patches/rbx_kernel_log.cmake.")
    endif()
    string(REPLACE "${_before}" "${_after}" _rbx_klog "${_rbx_klog}")

    file(CONFIGURE OUTPUT "${_rbx_klog_output}" CONTENT "${_rbx_klog}" @ONLY)
    get_target_property(_rbx_kernel_sources xbox_kernel SOURCES)
    list(FILTER _rbx_kernel_sources EXCLUDE REGEX "(^|/)kernel_thunks[.]c$")
    set_property(TARGET xbox_kernel PROPERTY SOURCES ${_rbx_kernel_sources})
    target_sources(xbox_kernel PRIVATE "${_rbx_klog_output}")
    target_include_directories(xbox_kernel PRIVATE "${XBOXRECOMP_DIR}/src/kernel")
endif()
