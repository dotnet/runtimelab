# Copyright (c) 2025 Vladimir Sadov
#
# Permission is hereby granted, free of charge, to any person
# obtaining a copy of this software and associated documentation
# files (the "Software"), to deal in the Software without
# restriction, including without limitation the rights to use,
# copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the
# Software is furnished to do so, subject to the following
# conditions:
#
# The above copyright notice and this permission notice shall be
# included in all copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
# EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES
# OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
# NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT
# HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
# WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
# FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
# OTHER DEALINGS IN THE SOFTWARE.
#
# SatoriEscapeCheck.py
#

# SatoriEscapeCheck.py <link.exe or objdump> <configuration> <object file of SatoriEscape.cpp>
#
# Fails the build if the code that the write barriers run when an object escapes may change vector registers, because it uses
# them, or because it calls something that is not in the file. See the comments at SatoriEscapeWorker.

import os
import re
import subprocess
import sys

# v, its parts (q, d, s, h, b) and the SVE registers (z, p)
VECTOR_REGISTER = re.compile(r"(?<![\w@?$])[vqdshbzp]\d+(?![\w@?$])")

# A call or a jump to a function. Jumps inside of the function go to an address or to a label, which starts with $.
CALL = re.compile(r"(?:b[lr]+ |b (?!0x|\$))(.+)")

# EscapeReachable is not inlined on purpose. Clang may also not inline the lambda in it.
# Compilers may move unlikely code into .cold functions, and clang may move repeated code into OUTLINED_FUNCTION_*.
NOT_INLINED = r"\?EscapeReachable@SatoriRegion@@|_+Z+N12SatoriRegion15EscapeReachable|_?SatoriEscapeWorker\.cold|_?OUTLINED_FUNCTION_"


def fail(message):
    # ?function@class@@... -> class::function
    message = re.sub(r"\?(\w+)@(\w+)@@[\w@?$]*", r"\2::\1", message)
    # MSBuild recognizes errors in this format.
    sys.exit(f"SatoriEscape.cpp : error : {message} (see the comments at SatoriEscapeWorker)")


def run(*command):
    # objdump translates its output in other locales.
    env = {**os.environ, "LC_ALL": "C"}
    return subprocess.run(command, stdout=subprocess.PIPE, check=True, env=env).stdout.decode("utf-8", "replace")


# Returns a dictionary: function -> list of its instructions. In those that call functions, the target is a name.
# This is for link.exe, and for objdump with Mach-O files. They show the names in the instructions.
def disassemble(*command):
    functions = {}
    for line in run(*command).splitlines():
        if re.match(r"[^\s$].*:$", line):
            code = functions.setdefault(re.split("[ :]", line)[0], [])
        elif re.match(r"\s+[0-9A-Fa-f]+:\s", line):
            # The comments, which only objdump has, may contain the text of an assert.
            code.append(" ".join(line.split(":", 1)[1].split(";")[0].split()))
    return functions


# The same for objdump with ELF files, where the names are in the relocations.
def disassemble_elf(objdump, obj):
    dump = run(objdump, "-d", "-r", "--no-show-raw-insn", obj)
    # Calls to a local function refer to its section. There is one function per section, see -ffunction-sections.
    sections = dict(re.findall(r"^Disassembly of section (.+):\s+[0-9a-f]+ <(.+)>:$", dump, re.MULTILINE))
    functions = {}
    for line in dump.splitlines():
        function = re.match(r"[0-9a-f]+ <(.+)>:$", line)
        relocation = re.match(r"\s+[0-9a-f]+:\s+[A-Z]\w+\s+(.+?)([+-]0x[0-9a-f]+)?$", line)
        instruction = re.match(r"\s+[0-9a-f]+:\s+(.+)", line)
        if function:
            code = functions.setdefault(function[1], [])
        elif relocation:
            # The actual target of the previous instruction, if that is a call or any other branch.
            if re.match("b|cb|tb", code[-1]):
                code[-1] = "bl " + sections.get(relocation[1], relocation[1])
        elif instruction:
            # address <function+offset> -> function, also because an address may look like a register, for example b0
            code.append(re.sub(r"(0x)?[0-9a-f]+ <(.+?)(\+0x[0-9a-f]+)?>( //.*)?$", r"\2", " ".join(instruction[1].split())))
    return functions


tool, config, obj = sys.argv[1:]
debug = config.lower() == "debug"
release = config.lower() not in ("debug", "checked")

# These calls are allowed:
# - Checks of the stack use only general registers.
# - Nothing throws here, so the code that cleans up after an exception never runs.
# - After a failed assert the registers do not matter.
# - Debug builds contain the code for includeCollectibleAllocator, which is false here. It is a virtual call.
if os.path.basename(tool).lower() == "link.exe":
    functions = disassemble(tool, "/dump", "/nologo", "/disasm:nobytes", obj)
    allowed_call = r"__security_(push|pop)_cookie$|DbgAssertDialog$|_CrtDbgReportW$|_wassert$"
    if debug:
        allowed_call += r"|_RTC_CheckStackVars$|__RTC_memset$|\?GetLoaderAllocatorObjectForGC@GCToEEInterface@@"
else:
    with open(obj, "rb") as file:
        mach_o = file.read(4) == b"\xcf\xfa\xed\xfe"
    if mach_o:
        functions = disassemble(tool, "--macho", "-d", "--no-show-raw-insn", obj)
    else:
        functions = disassemble_elf(tool, obj)
    allowed_call = r"_+(stack_chk_fail|Unwind_Resume)$"
    if not release:
        allowed_call += r"|_?(GetCurrentProcessId|fprintf|__fprintf_chk|DebugBreak)$|_+assert\w*$|_+Z6Assert"
    if debug:
        allowed_call += r"|_+ZN15GCToEEInterface29GetLoaderAllocatorObjectForGC|x\d+$"

# SatoriEscapeWorker and everything in this file that it calls (on Apple platforms the name has one more _)
reachable = [name for name in functions if name.lstrip("_") == "SatoriEscapeWorker"]
for name in reachable:
    for instruction in functions[name]:
        if VECTOR_REGISTER.search(instruction):
            fail(f"{name} uses a vector register: {instruction}")

        call = CALL.match(instruction)
        if call and call[1] not in reachable and not re.match(allowed_call, call[1]):
            target = call[1]
            if target not in functions:
                fail(f"{name} calls something outside of this file: {target}")
            # Little is inlined in Debug builds.
            if not debug and not re.match(NOT_INLINED, target):
                fail(f"{name} has a call that is not inlined: {target}")
            reachable.append(target)

# There is always at least EscapeReachable. If not, there is no code in the file, or it was not recognized.
if len(reachable) < 2:
    fail(f"cannot find the code in {obj}")
