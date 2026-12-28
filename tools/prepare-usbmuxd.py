"""Constrain the pinned upstream daemon to USB Personal Hotspot configurations."""
from pathlib import Path


path = Path("src/usb.c")
text = path.read_text()
marker = "\t\t// iBridge/T2 may be owned by a kernel driver"
start = text.index(marker)
end = text.index("\t\tfor(k = 0", start)
text = text[:start] + """\t\t/* USB Tether only uses configurations that expose Apple USB Ethernet. */
\t\tint has_tether = 0;
\t\tfor (k = 0; k < config->bNumInterfaces; k++) {
\t\t\tconst struct libusb_interface_descriptor *tether = &config->interface[k].altsetting[0];
\t\t\tif (tether->bInterfaceClass == 255 && tether->bInterfaceSubClass == 253 &&
\t\t\t    tether->bInterfaceProtocol == 1) has_tether = 1;
\t\t}
\t\tif (!has_tether) {
\t\t\tlibusb_free_config_descriptor(config);
\t\t\tcontinue;
\t\t}
""" + text[end:]
start = text.index("\t\t// If set configuration is required, try to first detach")
end = text.index("\t\t\tif((res = libusb_set_configuration", start)
text = text[:start] + """\t\t/* A configuration change may fail if an existing USB driver owns it. */
\t\tif (config->bConfigurationValue != current_config) {
""" + text[end:]
text = text.replace(
    'usbmuxd_log(LL_WARNING, "Could not set configuration %d for device %d-%d: %s", j, bus, address, libusb_error_name(res));',
    'found = 0;\n\t\t\t\tusbmuxd_log(LL_WARNING, "Could not set configuration %d for device %d-%d: %s", j, bus, address, libusb_error_name(res));',
    1,
)
path.write_text(text)
