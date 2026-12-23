# Dot-source in PowerShell:  . .\scripts\idf_env.ps1
# Points the shell at the user-supplied ESP-IDF 5.5.5 toolchain (read-only third party). Runs no script from those folders.
$idf = "C:\dev\esp\idf-toolchain\idf"
$env:IDF_PATH = "$idf\frameworks\5.5.5"
$env:IDF_TOOLS_PATH = $idf
$env:IDF_PYTHON_ENV_PATH = "$idf\penvs\5.5.5"
$env:IDF_COMPONENT_MANAGER = "0"       # no registry access: the project uses no managed components
$env:PATH = "$idf\penvs\5.5.5\Scripts;C:\dev\esp\xtensa-esp-elf\xtensa-esp-elf\bin;" +
            "$idf\tools\cmake\3.30.2\bin;$idf\tools\ninja\1.12.1;" +
            "$idf\tools\ccache\4.12.1\ccache-4.12.1-windows-x86_64;" +
            "$idf\tools\riscv32-esp-elf\esp-14.2.0_20260121\riscv32-esp-elf\bin;$env:PATH"
$env:ESP_ROM_ELF_DIR = "$idf\tools\esp-rom-elfs\20241011\"
