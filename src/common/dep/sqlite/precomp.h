// sqlite does not use precomp.h, but we verify that the define for the DLL exports is set in the project
#ifndef SQLITE_API
#pragma message ( __FILE__ "SQLITE_API not defined!" )
#endif
