# Keep the builder's folder names (and user name) out of the compiled firmware.
Import("env")

for variable, label in (("PROJECT_PACKAGES_DIR", "pkg"), ("PROJECT_DIR", "vhs-netcam"), ("PROJECT_CORE_DIR", "pio")):
    path = env.subst("$" + variable)
    for form in {path, path.replace("\\", "/")}:
        env.Append(CCFLAGS=["-ffile-prefix-map=%s=%s" % (form, label)])
