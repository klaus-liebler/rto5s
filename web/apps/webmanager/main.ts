// SPDX-License-Identifier: MIT
// The web manager: Wi-Fi set-up and system view with update, composed from @rto5s/webmanager-parts.
import "@rto5s/webmanager-parts/style.css";
import { start, systemPage, wifiPage } from "@rto5s/webmanager-parts";

start({ productName: "rto5s Web-Manager" }, [wifiPage, systemPage]);
