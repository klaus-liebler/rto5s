// SPDX-License-Identifier: MIT
// The page of the ESP32-S3 I/O demo (apps/esp32s3/io_demo.cpp): the on-board RGB LED, then the web
// manager's Wi-Fi and system pages, composed from @rto5s/webmanager-parts.
import "@rto5s/webmanager-parts/style.css";
import { ledPage, start, systemPage, wifiPage } from "@rto5s/webmanager-parts";

start({ productName: "rto5s ESP32-S3 I/O" }, [ledPage, wifiPage, systemPage]);
