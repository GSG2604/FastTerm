# Security

## Reporting

Please report vulnerabilities through GitHub's private vulnerability reporting ("Security" tab ->
"Report a vulnerability") rather than in a public issue.

## Threat model

Any program running in the terminal is untrusted, and so is any text it shows (`cat` of a file, ssh
output, a log). It must not be able to:

- type keys as if it were the user;
- read the clipboard;
- hang or crash the terminal;
- draw outside its own tab or pane.

## Review (2026-12)

Fixed:

- **Console server integer overflows.** A console program could crash FastTerm (every tab) or read
  FastTerm memory:
  - in ReadConsole, through a 32-bit size sum that wrapped;
  - in Write/ReadConsoleOutput, through huge rectangles.

  Sizes are now computed in 64 bits and checked against the client's real buffer.
- **Paste.** Control characters (C0 except tab and newlines, DEL, C1) are stripped from pasted text.
  Before this, a hidden `ESC[201~` could end a bracketed paste early and run what follows.
- **Titles** (OSC 0/2 and SetConsoleTitle) have no control characters and are limited to 1024
  characters.
- **DLLs and hardening.** `uxtheme.dll` is loaded only from System32. The build uses `/guard:cf` and
  `/CETCOMPAT`.

Checked:

- **Query replies** (DA, DA2, DSR, OSC 4/10/11/12) are only numbers and fixed formats. Nothing the
  program controls is echoed back.
- **OSC 52** only writes and can be turned off in the settings. Reading (`?`) gets no reply.
- **8-bit C1** bytes are not parsed as sequences.
- **Limits.** CSI parameters are capped at 65535, with at most 32 parameters. REP is limited to the
  screen. Unterminated OSC/DCS strings are dropped at 8 MB.
- **Legacy cell APIs** clip to the buffer.
- **Fuzzing.** `tests\fuzz_vt.bat` feeds random and mutated VT with AddressSanitizer.

Open:

- Fuzzing the console server itself (malformed driver messages) needs a client that sends broken
  messages. It is not done yet.
