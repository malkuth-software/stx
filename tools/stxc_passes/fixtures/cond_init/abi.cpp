// Stage 5: C ABI records versioned by struct_size.
namespace fixture {

extern "C" {
struct fx_service_v1 {
    unsigned int struct_size;
    int (*open)(int);
    // Added in version 1: past the end of a version 0 caller's record.
    int (*close)(int);
};
}

int close_unchecked(const fx_service_v1* service, const int handle) {
    return (*service).close(handle); // expect: cond-init-abi
}

int close_checked(const fx_service_v1* service, const int handle) {
    if ((*service).struct_size < sizeof(fx_service_v1)) {
        return -1;
    }
    return (*service).close(handle);
}

int close_checked_through_a_local(const fx_service_v1* service, const int handle) {
    const unsigned int size = (*service).struct_size;
    if (size >= sizeof(fx_service_v1)) {
        return (*service).close(handle);
    }
    return -1;
}

int close_checked_too_short(const fx_service_v1* service, const int handle) {
    if ((*service).struct_size < 16U) {
        return -1;
    }
    const int opened = (*service).open(handle);
    return opened + (*service).close(handle); // expect: cond-init-abi
}

} // namespace fixture
