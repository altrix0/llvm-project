#include <stdio.h>

int main() {
    const char* secret = "This is a secret message!";
    const char* password = "MyP@ssw0rd123";
    const char* greeting = "Hello, World!";
    
    printf("%s\n", greeting);
    printf("Secret: %s\n", secret);
    printf("Password: %s\n", password);
    
    return 0;
}
