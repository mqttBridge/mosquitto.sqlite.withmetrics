R=../..
include ${R}/config.mk

PLUGIN_NAME=mosquitto_flow_metrics
LOCAL_CFLAGS+=
LOCAL_CPPFLAGS+=
LOCAL_LDFLAGS+=
LOCAL_LIBADD+=-lcjson
OBJS=flow_metrics.o
OBJS_EXTERNAL=

all : binary

include ${R}/plugins/plugin.mk