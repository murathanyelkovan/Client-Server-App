#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <ncurses.h>

#define PORT 8080
#define BUFFER_SIZE 1024

/**
 * Example function to open a file in ncurses for editing.
 * Press F2 to exit the editor.
 */
void openFileWithNcurses(const char *filename) {
    FILE *file = fopen(filename, "r");
    if (!file) {
        perror("Error opening file for ncurses");
        return;
    }

    // We read the entire content into a buffer for demonstration
    char content[100000];
    memset(content, 0, sizeof(content));

    char line[1024];
    while (fgets(line, sizeof(line), file)) {
        strncat(content, line, sizeof(content) - strlen(content) - 1);
    }
    fclose(file);

    // Ncurses start
    initscr();
    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    clear();
    printw("%s", content);
    refresh();

    int ch;
    while ((ch = getch()) != KEY_F(2)) {
        size_t len = strlen(content);
        if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
            // handle backspace
            if (len > 0) {
                content[len - 1] = '\0';
                clear();
                printw("%s", content);
                refresh();
            }
        } else {
            // add character
            if (len < sizeof(content) - 1) {
                content[len] = (char)ch;
                content[len + 1] = '\0';
                addch(ch);
                refresh();
            }
        }
    }
    endwin();

    // Save the edited content back to the file
    file = fopen(filename, "w");
    if (file) {
        fputs(content, file);
        fclose(file);
        printf("Changes saved to '%s'.\n", filename);
    } else {
        perror("Error saving file");
    }
}

int main() {
    int sock;
    struct sockaddr_in serv_addr;
    char buffer[BUFFER_SIZE] = {0};

    // Create socket
    if ((sock = socket(AF_INET, SOCK_STREAM, 0)) < 0) {
        perror("Socket creation error");
        return -1;
    }

    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(PORT);

    // Convert address "127.0.0.1" => binary form
    if (inet_pton(AF_INET, "127.0.0.1", &serv_addr.sin_addr) <= 0) {
        perror("Invalid address");
        return -1;
    }

    // Connect to the server
    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        perror("Connection Failed");
        return -1;
    }

    printf("Connected to the server.\n");

    // Read the server's initial welcome message
    int valread = read(sock, buffer, BUFFER_SIZE);
    if (valread > 0) {
        buffer[valread] = '\0';
        printf("Server: %s\n", buffer);
    }

    while (1) {
        printf("\nEnter command (list, download <file>, upload <file>, exit): ");
        fflush(stdout);

        memset(buffer, 0, sizeof(buffer));
        if (!fgets(buffer, BUFFER_SIZE, stdin)) {
            break; // user closed
        }
        buffer[strcspn(buffer, "\n")] = '\0';

        if (strncmp(buffer, "exit", 4) == 0) {
            printf("Exiting...\n");
            send(sock, buffer, strlen(buffer), 0);
            break;
        }

        // Send the command to the server
        send(sock, buffer, strlen(buffer), 0);

        // ---- If command is "download <file>" ----
        if (strncmp(buffer, "download", 8) == 0) {
            char filename[BUFFER_SIZE];
            memset(filename, 0, sizeof(filename));
            strncpy(filename, buffer + 9, sizeof(filename) - 1);

            printf("Downloading file '%s'...\n", filename);

            // 1) Receive the first chunk to see if it's a locked/error message
            char firstbuf[BUFFER_SIZE];
            memset(firstbuf, 0, sizeof(firstbuf));
            int n = recv(sock, firstbuf, sizeof(firstbuf), 0);
            if (n <= 0) {
                // No data or connection lost
                printf("Error: No data received.\n");
                continue;
            }
            firstbuf[n] = '\0';

            // 2) Check if this chunk is a locked/error message
            if (strstr(firstbuf, "locked") ||
                strstr(firstbuf, "Error")  ||
                strstr(firstbuf, "not found")) 
            {
                // It's a server error or lock message
                printf("Server: %s\n", firstbuf);

                // If there's no <EOF> in it, read until we find <EOF>
                if (!strstr(firstbuf, "<EOF>")) {
                    while (1) {
                        memset(firstbuf, 0, sizeof(firstbuf));
                        n = recv(sock, firstbuf, sizeof(firstbuf), 0);
                        if (n <= 0) break;
                        if (strstr(firstbuf, "<EOF>")) break;
                    }
                }
                // We do not create or remove any file in this case
                continue;
            }

            // 3) Otherwise, it's the start of file content => create local file
            FILE *f = fopen(filename, "wb");
            if (!f) {
                perror("Error creating local file");
                // discard remaining data
                if (!strstr(firstbuf, "<EOF>")) {
                    while (1) {
                        n = recv(sock, firstbuf, sizeof(firstbuf), 0);
                        if (n <= 0 || strstr(firstbuf, "<EOF>")) break;
                    }
                }
                continue;
            }

            // 4) Check if <EOF> is in the first chunk
            char *eofPos = strstr(firstbuf, "<EOF>");
            if (eofPos) {
                // Write only up to <EOF>
                size_t data_len = (size_t)(eofPos - firstbuf);
                fwrite(firstbuf, 1, data_len, f);
                fclose(f);
                printf("File '%s' downloaded successfully.\n", filename);

                // Open in ncurses
                openFileWithNcurses(filename);

            } else {
                // No <EOF>, write the entire chunk
                fwrite(firstbuf, 1, n, f);

                // Keep reading until we find <EOF>
                while (1) {
                    memset(buffer, 0, sizeof(buffer));
                    valread = recv(sock, buffer, BUFFER_SIZE, 0);
                    if (valread <= 0) {
                        // connection lost
                        fclose(f);
                        printf("Error: Connection lost.\n");
                        break;
                    }
                    char *eofPos2 = strstr(buffer, "<EOF>");
                    if (eofPos2) {
                        size_t data_len = (size_t)(eofPos2 - buffer);
                        fwrite(buffer, 1, data_len, f);
                        fclose(f);
                        printf("File '%s' downloaded successfully.\n", filename);

                        // Open with ncurses
                        openFileWithNcurses(filename);
                        break;
                    } else {
                        // Normal data
                        fwrite(buffer, 1, valread, f);
                    }
                }
            }

        // ---- If command is "upload <file>" ----
        } else if (strncmp(buffer, "upload", 6) == 0) {
            char filename[BUFFER_SIZE];
            memset(filename, 0, sizeof(filename));
            strncpy(filename, buffer + 7, sizeof(filename) - 1);

            printf("Uploading file '%s'...\n", filename);

            FILE *file = fopen(filename, "rb");
            if (!file) {
                perror("Error opening file");
                continue;
            }
            memset(buffer, 0, BUFFER_SIZE);

            size_t bytesRead;
            while ((bytesRead = fread(buffer, 1, sizeof(buffer), file)) > 0) {
                send(sock, buffer, bytesRead, 0);
            }
            fclose(file);

            // Send <EOF> to signal end-of-file
            const char *eof_marker = "<EOF>";
            send(sock, eof_marker, strlen(eof_marker), 0);

            // Read server's response
            memset(buffer, 0, BUFFER_SIZE);
            valread = read(sock, buffer, BUFFER_SIZE);
            if (valread > 0) {
                buffer[valread] = '\0';
                printf("Server: %s\n", buffer);
            }

        // ---- If command is "list" ----
        } else if (strncmp(buffer, "list", 4) == 0) {
            memset(buffer, 0, BUFFER_SIZE);
            valread = read(sock, buffer, BUFFER_SIZE);
            if (valread > 0) {
                buffer[valread] = '\0';
                printf("Server: %s\n", buffer);
            }

        // ---- Otherwise ----
        } else {
            memset(buffer, 0, BUFFER_SIZE);
            valread = read(sock, buffer, BUFFER_SIZE);
            if (valread > 0) {
                buffer[valread] = '\0';
                printf("Server: %s\n", buffer);
            }
        }
    }

    close(sock);
    return 0;
}
