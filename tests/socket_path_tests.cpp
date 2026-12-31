#include <iiSDKCore/IO/LocalStream.h>
#include <FileOperations.h>
#include <iostream>

// Verify the service transport using the caller's own short-lived socket directory.
int main(int argc,char** argv) {
    if(argc!=2)return 2;
    ii::io::LocalListener listener;
    std::error_code error;
    if(!listener.open(iiFileProvider::fsio::path(argv[1]),error)){
        std::cerr<<error.message()<<'\n';return 1;
    }
    return 0;
}
