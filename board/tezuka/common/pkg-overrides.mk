# Build options for Buildroot's own packages (included from external.mk after
# every package .mk, so += lands behind the package's own options).

# libwebsockets: no HTTP/2. Mosquitto's websocket listeners and iio_ws_proxy
# only speak HTTP/1.1 upgrade, and the HPACK decoder is network-facing parser
# code nobody here uses (CVE-2026-19773; doc/security_audit_2026-12.md, V3).
LIBWEBSOCKETS_CONF_OPTS += -DLWS_WITH_HTTP2=OFF
