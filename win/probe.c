/* Windows bring-up check: what the port lookup sees, then PassThruOpen through the installed DLL. */
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>

#include "../j2534.h"

static void ports(void)
{
	HDEVINFO set = SetupDiGetClassDevsA(NULL, "USB", NULL, DIGCF_ALLCLASSES | DIGCF_PRESENT);
	if (set == INVALID_HANDLE_VALUE) {
		printf("SetupDiGetClassDevs failed (%lu)\n", GetLastError());
		return;
	}
	SP_DEVINFO_DATA d = { .cbSize = sizeof d };
	char id[200];
	DWORD i, hits = 0;
	for (i = 0; SetupDiEnumDeviceInfo(set, i, &d); i++) {
		if (!SetupDiGetDeviceInstanceIdA(set, &d, id, sizeof id, NULL)) {
			printf("device %lu: no instance id (%lu)\n", i, GetLastError());
			continue;
		}
		if (_strnicmp(id, "USB\\VID_18E1", 12))
			continue;
		hits++;
		printf("%s\n", id);
		HKEY k = SetupDiOpenDevRegKey(set, &d, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
		if (k == INVALID_HANDLE_VALUE) {
			printf("  SetupDiOpenDevRegKey failed (%lu)\n", GetLastError());
			continue;
		}
		char port[32] = "";
		DWORD n = sizeof port - 1, type = 0;
		LONG r = RegQueryValueExA(k, "PortName", NULL, &type, (BYTE *)port, &n);
		printf("  PortName: rc=%ld type=%lu value=%s\n", r, type, r ? "-" : port);
		RegCloseKey(k);
	}
	printf("%lu USB devices, %lu with VID 18E1\n", i, hits);
	SetupDiDestroyDeviceInfoList(set);
}

static void open_dll(void)
{
	char path[MAX_PATH] = "libj2534_mongoose.dll";
	DWORD n = sizeof path;
	if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\PassThruSupport.04.04\\libj2534_mongoose - MongoosePro GM II",
			 "FunctionLibrary", RRF_RT_REG_SZ, NULL, path, &n))
		printf("not registered, trying %s next to the probe\n", path);
	HMODULE lib = LoadLibraryA(path);
	if (!lib) {
		printf("LoadLibrary %s failed (%lu)\n", path, GetLastError());
		return;
	}
	printf("DLL: %s\n", path);
	typeof(PassThruOpen) *open = (void *)GetProcAddress(lib, "PassThruOpen");
	typeof(PassThruClose) *close = (void *)GetProcAddress(lib, "PassThruClose");
	typeof(PassThruReadVersion) *version = (void *)GetProcAddress(lib, "PassThruReadVersion");
	typeof(PassThruGetLastError) *lasterr = (void *)GetProcAddress(lib, "PassThruGetLastError");
	uint32_t dev;
	char e[80] = "", fw[80] = "", dll[80] = "", api[80] = "";
	int32_t rc = open(NULL, &dev);
	lasterr(e);
	printf("PassThruOpen: rc=0x%02X %s\n", (unsigned)rc, rc ? e : "");
	if (rc)
		return;
	version(dev, fw, dll, api);
	printf("firmware %s, %s\n", fw, dll);
	close(dev);
}

int main(void)
{
	const char *env = getenv("MONGOOSE_PORT");
	if (env)
		printf("MONGOOSE_PORT=%s\n", env);
	ports();
	open_dll();
	printf("\nPress Enter to close.\n");
	getchar();
	return 0;
}
