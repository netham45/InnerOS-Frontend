/* Link-time import metadata only, like mouse-stub.c: the SONAME is libSceMbus.sprx (libScePad's own dependency), and the SDK's
 * loader resolves the name by NID against the real module. */
__asm__(".global sceMbusSetHidPermittedUsableMode\n"
        ".type sceMbusSetHidPermittedUsableMode @function\n"
        "sceMbusSetHidPermittedUsableMode:\n");
