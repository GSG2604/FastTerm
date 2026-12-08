"""VT compatibility probe: run it INSIDE the terminal to test (FastTerm, Windows Terminal...).

Part 1 (automatic): sends each standard query followed by DA1 (which every terminal answers) and records
what came back before the DA1 reply. No answer = not implemented (or deliberately silent).
Part 2 (visual): prints a sheet of features to check by eye.

Report: tests/vt_compat_<terminal>.txt next to this file.
Usage:  python tests\\vt_compat.py [name]      (name only labels the report, e.g. fastterm / wt)
"""
import ctypes
import msvcrt
import os
import sys
import time

ESC = "\x1b"
CSI = ESC + "["
OSC = ESC + "]"
DCS = ESC + "P"
ST = ESC + "\\"

k32 = ctypes.windll.kernel32
h_out, h_in = k32.GetStdHandle(-11), k32.GetStdHandle(-10)
mode_out, mode_in = ctypes.c_uint(), ctypes.c_uint()
k32.GetConsoleMode(h_out, ctypes.byref(mode_out))
k32.GetConsoleMode(h_in, ctypes.byref(mode_in))
k32.SetConsoleMode(h_out, mode_out.value | 0x4)          # VT processing
k32.SetConsoleMode(h_in, 0x200)                         # VT input only: no line mode, no echo
k32.SetConsoleOutputCP(65001)
sys.stdout.reconfigure(encoding="utf-8")


def w(s):
    sys.stdout.write(s)
    sys.stdout.flush()


def drain(t=0.05):
    end = time.time() + t
    while time.time() < end:
        while msvcrt.kbhit():
            msvcrt.getwch()
        time.sleep(0.005)


def ask(q, timeout=1.0):
    """The reply to q, '' if none came before DA1's, None if not even DA1 came back."""
    drain()
    w(q + CSI + "c")
    buf, end = "", time.time() + timeout
    while time.time() < end:
        while msvcrt.kbhit():
            buf += msvcrt.getwch()
        i = buf.find(CSI + "?")
        while i >= 0:
            j = i + 3
            while j < len(buf) and (buf[j].isdigit() or buf[j] == ";"):
                j += 1
            if j < len(buf) and buf[j] == "c":
                return buf[:i]
            if j >= len(buf):
                break
            i = buf.find(CSI + "?", i + 1)
        time.sleep(0.005)
    return None


def show(s):
    return s.replace(ESC, "ESC ").replace("\x07", " BEL") if s else s


QUERIES = [
    ("Identidad", [
        ("DA1 (atributos primarios)", CSI + "c", "básica"),
        ("DA2 (atributos secundarios)", CSI + ">c", "básica"),
        ("DA3 (id de la unidad)", CSI + "=c", "rara"),
        ("XTVERSION (nombre y versión)", CSI + ">0q", "común"),
    ]),
    ("Estado y cursor", [
        ("DSR 5 (estado)", CSI + "5n", "básica"),
        ("DSR 6 (posición del cursor)", CSI + "6n", "básica"),
        ("DECXCPR (posición, variante DEC)", CSI + "?6n", "común"),
        ("Tema claro/oscuro (?996n)", CSI + "?996n", "nueva"),
    ]),
    ("Tamaños (CSI t)", [
        ("14t ventana / área de texto en px", CSI + "14t", "común"),
        ("16t tamaño de celda en px", CSI + "16t", "común"),
        ("18t área de texto en celdas", CSI + "18t", "común"),
        ("19t pantalla en celdas", CSI + "19t", "rara"),
        ("13t posición de la ventana", CSI + "13t", "rara"),
    ]),
    ("Colores (OSC)", [
        ("OSC 10 color de texto", OSC + "10;?" + ST, "común"),
        ("OSC 11 color de fondo", OSC + "11;?" + ST, "común"),
        ("OSC 12 color del cursor", OSC + "12;?" + ST, "común"),
        ("OSC 4 paleta (color 1)", OSC + "4;1;?" + ST, "común"),
    ]),
    ("Consulta de ajustes (DECRQSS / XTGETTCAP)", [
        ("DECRQSS SGR actual", DCS + "$qm" + ST, "común"),
        ("DECRQSS márgenes (DECSTBM)", DCS + "$qr" + ST, "común"),
        ("DECRQSS forma del cursor", DCS + "$q q" + ST, "común"),
        ("XTGETTCAP TN (nombre terminfo)", DCS + "+q544e" + ST, "común"),
        ("XTGETTCAP colors", DCS + "+q636f6c6f7273" + ST, "común"),
    ]),
    ("Teclado y gráficos", [
        ("Kitty keyboard (?u)", CSI + "?u", "nueva"),
        ("Kitty graphics (consulta)", ESC + "_Gi=31,s=1,v=1,a=q,t=d,f=24;AAAA" + ST, "nueva"),
        ("Sixel: registros de color (XTSMGRAPHICS)", CSI + "?1;1;0S", "rara"),
    ]),
]

# DECRQM: which modes the terminal says it knows (0 = unknown, 1 set, 2 reset, 3 always set, 4 always reset)
MODES_ANSI = [(4, "IRM inserción"), (20, "LNM nueva línea")]
MODES_DEC = [
    (1, "DECCKM teclas de cursor"), (3, "DECCOLM 132 col"), (5, "DECSCNM pantalla inversa"), (6, "DECOM origen"),
    (7, "DECAWM ajuste de línea"), (12, "parpadeo del cursor"), (25, "cursor visible"), (47, "pantalla alterna"),
    (66, "DECNKM teclado numérico"), (69, "DECLRMM márgenes izq/der"), (1000, "ratón: clics"),
    (1002, "ratón: arrastre"), (1003, "ratón: todo"), (1004, "eventos de foco"), (1005, "ratón UTF-8"),
    (1006, "ratón SGR"), (1015, "ratón urxvt"), (1016, "ratón SGR en píxeles"), (1047, "alterna (1047)"),
    (1048, "guardar cursor (1048)"), (1049, "alterna + cursor"), (2004, "pegado entre corchetes"),
    (2026, "salida sincronizada"), (2027, "grafemas (2027)"), (2031, "aviso de cambio de tema"),
    (2048, "aviso de tamaño en banda"), (9001, "win32-input-mode"),
]
DECRPM = {"0": "desconocido", "1": "activo", "2": "inactivo", "3": "siempre activo", "4": "siempre inactivo"}


def main():
    name = sys.argv[1] if len(sys.argv) > 1 else "terminal"
    lines = [f"Prueba de compatibilidad VT: {name}  ({time.strftime('%Y-%m-%d %H:%M')})", ""]
    w(CSI + "2J" + CSI + "H" + "Preguntando al terminal...\r\n")
    if ask("") is None:
        print("El terminal no responde ni a DA1: no se puede seguir.")
        return
    yes = no = 0
    for group, items in QUERIES:
        lines.append(f"== {group}")
        for label, q, kind in items:
            r = ask(q)
            ok = bool(r)
            yes += ok
            no += not ok
            lines.append(f"  [{'sí' if ok else '--'}] {label:44} ({kind})  {show(r) if r else 'sin respuesta'}")
        lines.append("")
    lines.append("== Modos (DECRQM)")
    for private, table in (("", MODES_ANSI), ("?", MODES_DEC)):
        for num, label in table:
            r = ask(CSI + private + str(num) + "$p")
            state = None
            if r and "$y" in r:
                state = r.split(";")[-1].split("$")[0]
            ok = state not in (None, "0")
            yes += ok
            no += not ok
            what = DECRPM.get(state, "sin respuesta a DECRQM") if state is not None else "sin respuesta a DECRQM"
            lines.append(f"  [{'sí' if ok else '--'}] {private}{num:<5} {label:34} {what}")
    lines.append("")
    lines.append(f"Respondidas: {yes}   Sin respuesta: {no}")
    lines.append("(Sin respuesta a DECRQM no significa que el modo no funcione: solo que no se puede consultar.)")

    k32.SetConsoleMode(h_in, mode_in.value)
    visual(lines)
    out = os.path.join(os.path.dirname(os.path.abspath(__file__)), f"vt_compat_{name}.txt")
    with open(out, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")
    w(CSI + "0m\r\n" + "\r\n".join(lines) + f"\r\n\r\nInforme guardado en {out}\r\n")


def visual(lines):
    """A sheet to check by eye; what each row should look like is written on it."""
    R = CSI + "0m"
    rows = [
        ("SGR básicos", f"{CSI}1mnegrita{R} {CSI}2mtenue{R} {CSI}3mcursiva{R} {CSI}4msubrayado{R} "
                        f"{CSI}7minverso{R} {CSI}9mtachado{R} {CSI}53msobrerrayado{R} {CSI}5mparpadeo{R} [{CSI}8moculto{R}]"),
        ("Subrayados (4:n)", f"{CSI}4:1msimple{R} {CSI}4:2mdoble{R} {CSI}4:3mondulado{R} {CSI}4:4mpuntos{R} "
                             f"{CSI}4:5mguiones{R} {CSI}21mdoble(21){R}"),
        ("Color de subrayado (58)", f"{CSI}4;58;2;255;0;0msubrayado rojo{R} {CSI}4:3;58:5:46mondulado verde{R}"),
        ("16 colores", "".join(f"{CSI}{30 + i}m#{R}" for i in range(8)) + "".join(f"{CSI}{90 + i}m#{R}" for i in range(8))),
        ("256 colores", "".join(f"{CSI}48;5;{i}m {R}" for i in range(16, 232, 6))),
        ("Color real", "".join(f"{CSI}48;2;{i * 4};{255 - i * 4};128m {R}" for i in range(64))),
        ("Hipervínculo (OSC 8)", f"{OSC}8;;https://example.com{ST}texto enlazado{OSC}8;;{ST} (debería ser clicable)"),
        ("Caracteres anchos", "日本語テスト | 한국어 | 中文 (cada uno ocupa 2 celdas)"),
        ("Emoji", "😀 👍🏽 👨‍👩‍👧 🇪🇸 (familia y bandera = 1 grafema, 2 celdas)"),
        ("Combinados", "é ä ñ (acentos encima, 1 celda cada uno)"),
        ("Dibujo DEC (ESC ( 0)", f"{ESC}(0lqqwqqk x  x  x tqqnqqu mqqvqqj{ESC}(B"),
        ("Bloques", "▀▄█▌▐░▒▓ 🬀🬁🬂 𜺨𜺫 (sextantes / octantes)"),
        ("REP (CSI b)", f"x{CSI}9b (diez x)"),
    ]
    w(CSI + "2J" + CSI + "H" + R + "Hoja visual: comprueba cada fila\r\n\r\n")
    for label, s in rows:
        w(f"{label:26}{s}{R}\r\n")
    # double width / height lines
    w(f"{ESC}#6Línea doble ancho (ESC # 6){R}\r\n")
    w(f"{ESC}#3Doble alto (ESC # 3){R}\r\n{ESC}#4Doble alto (ESC # 4){R}\r\n")
    # left/right margins: text should stay inside columns 10..30
    w(f"{CSI}?69h{CSI}10;30s{CSI}11G" + "márgenes izq/der: este texto debería quedarse entre las columnas 10 y 30 " +
      f"{CSI}s{CSI}?69l{R}\r\n\r\n")
    w("Pulsa una tecla para ver el informe...")
    msvcrt.getwch()
    lines.append("")
    lines.append("Hoja visual: revisada a ojo (las filas que fallan, apúntalas).")


if __name__ == "__main__":
    try:
        main()
    finally:
        k32.SetConsoleMode(h_in, mode_in.value)
        k32.SetConsoleMode(h_out, mode_out.value)
