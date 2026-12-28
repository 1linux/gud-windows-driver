#pragma once

// GUD (Generic USB Display) wire protocol, version 1.
// Derived from include/drm/gud.h of the Linux kernel (SPDX-License-Identifier: MIT, Copyright 2020 Noralf Tronnes).
// All fields are little endian, which matches every Windows target architecture.

#include <cstdint>

namespace Gud
{
    constexpr uint32_t DISPLAY_MAGIC = 0x1d50614d;

    constexpr uint32_t DISPLAY_FLAG_STATUS_ON_SET = 1u << 0;
    constexpr uint32_t DISPLAY_FLAG_FULL_UPDATE   = 1u << 1;

    constexpr uint8_t COMPRESSION_LZ4 = 1u << 0;

    constexpr uint32_t MODE_FLAG_INTERLACE = 1u << 4;
    constexpr uint32_t MODE_FLAG_PREFERRED = 1u << 10;
    constexpr uint32_t MODE_FLAG_USER_MASK = 0x33ff; // bits 0-9, 12, 13

    constexpr uint32_t CONNECTOR_FLAG_POLL_STATUS = 1u << 0;

    enum Request : uint8_t
    {
        REQ_GET_STATUS                 = 0x00,
        REQ_GET_DESCRIPTOR             = 0x01,
        REQ_GET_FORMATS                = 0x40,
        REQ_GET_PROPERTIES             = 0x41,
        REQ_GET_CONNECTORS             = 0x50,
        REQ_GET_CONNECTOR_PROPERTIES   = 0x51,
        REQ_SET_CONNECTOR_FORCE_DETECT = 0x53,
        REQ_GET_CONNECTOR_STATUS       = 0x54,
        REQ_GET_CONNECTOR_MODES        = 0x55,
        REQ_GET_CONNECTOR_EDID         = 0x56,
        REQ_SET_BUFFER                 = 0x60,
        REQ_SET_STATE_CHECK            = 0x61,
        REQ_SET_STATE_COMMIT           = 0x62,
        REQ_SET_CONTROLLER_ENABLE      = 0x63,
        REQ_SET_DISPLAY_ENABLE         = 0x64,
    };

    enum PixelFormat : uint8_t
    {
        FORMAT_NONE     = 0x00,
        FORMAT_R1       = 0x01,
        FORMAT_R8       = 0x08,
        FORMAT_XRGB1111 = 0x20,
        FORMAT_RGB332   = 0x30,
        FORMAT_RGB565   = 0x40,
        FORMAT_RGB888   = 0x50,
        FORMAT_XRGB8888 = 0x80,
        FORMAT_ARGB8888 = 0x81,
    };

    constexpr uint8_t STATUS_CODE_OK = 0x00;

    constexpr uint8_t CONNECTOR_STATUS_DISCONNECTED   = 0x00;
    constexpr uint8_t CONNECTOR_STATUS_CONNECTED      = 0x01;
    constexpr uint8_t CONNECTOR_STATUS_CONNECTED_MASK = 0x03;
    constexpr uint8_t CONNECTOR_STATUS_CHANGED        = 1u << 7;

    constexpr uint16_t PROPERTY_CONNECTOR_FIRST = 1;  // TV_LEFT_MARGIN
    constexpr uint16_t PROPERTY_CONNECTOR_LAST  = 12; // BACKLIGHT_BRIGHTNESS
    constexpr uint16_t PROPERTY_ROTATION        = 50;
    constexpr uint64_t ROTATION_0               = 1;

    constexpr size_t MAX_FORMATS    = 32;
    constexpr size_t MAX_PROPERTIES = 32;
    constexpr size_t MAX_CONNECTORS = 32;
    constexpr size_t MAX_MODES      = 128;
    constexpr size_t MAX_EDID       = 2048;

#pragma pack(push, 1)
    struct DisplayDescriptor
    {
        uint32_t magic;
        uint8_t  version;
        uint32_t flags;
        uint8_t  compression;
        uint32_t max_buffer_size;
        uint32_t min_width, max_width;
        uint32_t min_height, max_height;
    };

    struct Property
    {
        uint16_t prop;
        uint64_t val;
    };

    struct DisplayMode
    {
        uint32_t clock; // kHz
        uint16_t hdisplay, hsync_start, hsync_end, htotal;
        uint16_t vdisplay, vsync_start, vsync_end, vtotal;
        uint32_t flags;
    };

    struct ConnectorDescriptor
    {
        uint8_t  type;
        uint32_t flags;
    };

    struct SetBuffer
    {
        uint32_t x, y, width, height;
        uint32_t length;
        uint8_t  compression;
        uint32_t compressed_length;
    };

    struct StateHeader // followed by Property[]
    {
        DisplayMode mode;
        uint8_t     format;
        uint8_t     connector;
    };
#pragma pack(pop)

    static_assert(sizeof(DisplayDescriptor) == 30, "wire format");
    static_assert(sizeof(Property) == 10, "wire format");
    static_assert(sizeof(DisplayMode) == 24, "wire format");
    static_assert(sizeof(ConnectorDescriptor) == 5, "wire format");
    static_assert(sizeof(SetBuffer) == 25, "wire format");
    static_assert(sizeof(StateHeader) == 26, "wire format");
}
