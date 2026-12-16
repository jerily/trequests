# Copyright Jerily LTD. All Rights Reserved.
# SPDX-License-Identifier: MIT

# Supply the URL of a WebSocket echo server.
package require trequests 1.4
if {[llength $argv] != 1} {
    puts stderr "usage: [file tail [info script]] ws://127.0.0.1:8080/echo"
    exit 2
}

proc receive {ws event data} {
    switch -- $event {
        open  {$ws send text "Hello from Tcl"}
        text  {puts $data; $ws close 1000 "done"}
        close {set ::result [dict get $data code]}
        error {set ::result $data}
    }
}

set ws [::trequests::websocket [lindex $argv 0] -callback receive -timeout_connect 5000]
set timeout [after 10000 {set ::result "echo timed out"}]
try {
    vwait ::result
    if {$result ne "1000"} {error "WebSocket failed ($result)"}
} finally {
    after cancel $timeout
    $ws destroy
}
