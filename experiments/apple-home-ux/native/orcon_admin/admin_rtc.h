#pragma once
namespace adminboot {
void request();   // the next software restart is a management boot
bool active();    // this boot is the requested management boot (first call reads and clears the request)
}
