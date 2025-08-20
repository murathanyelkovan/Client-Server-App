#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <dirent.h>

#define PORT 8080
#define BUFFER_SIZE 1024
#define FILE_DIR "./files" // Directory where server stores files

// We will store lock info for up to 100 files
#define MAX_LOCKED_FILES 100

// Structure representing a file lock entry
typedef struct {
    char filename[BUFFER_SIZE];
    int locked; // 0 => not locked, 1 => locked
} FileLockInfo;

// Global lock table and mutex
static FileLockInfo g_fileLocks[MAX_LOCKED_FILES];
static pthread_mutex_t g_fileLockMutex = PTHREAD_MUTEX_INITIALIZER;

/**
 * Initialize the lock table (fill with zeros).
 * Called once at server startup.
 */
static void init_file_locks() {
    memset(g_fileLocks, 0, sizeof(g_fileLocks));
}

/**
 * Check if a file is locked in our table.
 * Returns 1 if locked, 0 if not locked.
 */
static int is_file_locked(const char *filename) {
    for (int i = 0; i < MAX_LOCKED_FILES; i++) {
        if (g_fileLocks[i].locked == 1 &&
            strcmp(g_fileLocks[i].filename, filename) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Lock a file. Return 0 => success, -1 => cannot lock (already locked or table full).
 */
static int lock_file(const char *filename) {
    // If already locked, return -1
    if (is_file_locked(filename)) {
        return -1;
    }
    // Find a free slot in the table
    for (int i = 0; i < MAX_LOCKED_FILES; i++) {
        if (g_fileLocks[i].locked == 0 &&
            g_fileLocks[i].filename[0] == '\0') {
            strncpy(g_fileLocks[i].filename, filename, BUFFER_SIZE - 1);
            g_fileLocks[i].locked = 1;
            return 0; 
        }
    }
    return -1; // table might be full
}

/**
 * Unlock a file, if we find it in the table.
 */
static void unlock_file(const char *filename) {
    for (int i = 0; i < MAX_LOCKED_FILES; i++) {
        if (strcmp(g_fileLocks[i].filename, filename) == 0) {
            g_fileLocks[i].locked = 0;
            g_fileLocks[i].filename[0] = '\0';
            return;
        }
    }
}

/**
 * merge_files: simple line-by-line merge.
 * If lines are identical, we write them directly; 
 * if lines differ, we insert conflict markers.
 * 
 * Return:
 *  - -1 on error (file I/O)
 *  -  0 if no conflicts
 *  -  1 if there were conflicts
 */
int merge_files(const char *server_file, const char *uploaded_file, const char *merged_file) {
    FILE *server = fopen(server_file, "r");
    FILE *uploaded = fopen(uploaded_file, "r");
    FILE *merged = fopen(merged_file, "w");

    if (!server || !uploaded || !merged) {
        perror("Error opening files during merge");
        if (server) fclose(server);
        if (uploaded) fclose(uploaded);
        if (merged) fclose(merged);
        return -1;
    }

    char server_line[BUFFER_SIZE];
    char uploaded_line[BUFFER_SIZE];
    int conflict_found = 0;

    while (1) {
        char *srv = fgets(server_line, BUFFER_SIZE, server);
        char *upd = fgets(uploaded_line, BUFFER_SIZE, uploaded);

        // If both are NULL, we've reached the end of both files
        if (!srv && !upd) {
            break;
        }
        if (srv && !upd) {
            fputs(server_line, merged);
            continue;
        }
        if (!srv && upd) {
            fputs(uploaded_line, merged);
            continue;
        }

        // Compare lines
        if (strcmp(server_line, uploaded_line) == 0) {
            fputs(server_line, merged);
        } else {
            conflict_found = 1;
            fputs("<<<<<<< SERVER VERSION\n", merged);
            fputs(server_line, merged);
            fputs("=======\n", merged);
            fputs(uploaded_line, merged);
            fputs(">>>>>>> CLIENT VERSION\n", merged);
        }
    }

    fclose(server);
    fclose(uploaded);
    fclose(merged);

    return conflict_found; // 1 => conflict, 0 => no conflict
}

/**
 * Send a list of files in FILE_DIR back to the client
 */
void send_file_list(int client_socket) {
    DIR *dir;
    struct dirent *entry;
    char buffer[BUFFER_SIZE] = "";

    dir = opendir(FILE_DIR);
    if (dir == NULL) {
        perror("Failed to open directory");
        strcpy(buffer, "Error: Unable to access file directory.\n");
        send(client_socket, buffer, strlen(buffer), 0);
        return;
    }

    strcat(buffer, "Available files:\n");
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_type == DT_REG) {
            strcat(buffer, entry->d_name);
            strcat(buffer, "\n");
        }
    }
    closedir(dir);

    send(client_socket, buffer, strlen(buffer), 0);
}

/**
 * handle_file_download:
 * If the file is locked, we send an error message + <EOF> so the client won't hang.
 * If it isn't locked, we lock it, open and send the file data + <EOF>.
 * We do NOT unlock immediately; the file remains locked until the client uploads (i.e. finishes editing).
 */
void handle_file_download(int client_socket, char *filename) {
    char filepath[BUFFER_SIZE];
    snprintf(filepath, BUFFER_SIZE, "%s/%s", FILE_DIR, filename);

    pthread_mutex_lock(&g_fileLockMutex);
    if (is_file_locked(filename)) {
        pthread_mutex_unlock(&g_fileLockMutex);

        // If locked, send the lock message + <EOF> and return.
        char *msg = "This file is currently locked by another user. Please try again later.\n<EOF>";
        send(client_socket, msg, strlen(msg), 0);
        return;
    }
    // Attempt to lock the file
    if (lock_file(filename) != 0) {
        pthread_mutex_unlock(&g_fileLockMutex);
        char *msg = "Error: Could not lock the file.\n<EOF>";
        send(client_socket, msg, strlen(msg), 0);
        return;
    }
    pthread_mutex_unlock(&g_fileLockMutex);

    // Now open the file
    FILE *file = fopen(filepath, "rb");
    if (!file) {
        // If file doesn't exist, unlock so it won't stay locked forever
        pthread_mutex_lock(&g_fileLockMutex);
        unlock_file(filename);
        pthread_mutex_unlock(&g_fileLockMutex);

        char *error_msg = "Error: File not found.\n<EOF>";
        send(client_socket, error_msg, strlen(error_msg), 0);
        return;
    }

    // Send the file content
    char buffer[BUFFER_SIZE];
    size_t bytesRead;
    while ((bytesRead = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        send(client_socket, buffer, bytesRead, 0);
    }
    fclose(file);

    // Finally, send <EOF> to signal end of download
    const char *eof_marker = "<EOF>";
    send(client_socket, eof_marker, strlen(eof_marker), 0);

    // We do NOT unlock here; the client is expected to upload (and then we unlock).
}

/**
 * handle_file_upload_with_merge:
 * 1) Receive the file from the client (until <EOF>).
 * 2) Merge with the server's existing file (line-by-line).
 * 3) If no conflict, overwrite. If conflict, keep a 'merged_...' file.
 * 4) Unlock the file.
 */
void handle_file_upload_with_merge(int client_socket, char *filename) {
    char server_file[BUFFER_SIZE], uploaded_file[BUFFER_SIZE], merged_file[BUFFER_SIZE];
    snprintf(server_file, BUFFER_SIZE, "%s/%s", FILE_DIR, filename);
    snprintf(uploaded_file, BUFFER_SIZE, "temp_%s", filename);
    snprintf(merged_file, BUFFER_SIZE, "%s/merged_%s", FILE_DIR, filename);

    FILE *uploaded = fopen(uploaded_file, "wb");
    if (!uploaded) {
        perror("Error creating temp file");
        return;
    }

    // Receive data from client until <EOF>
    char buffer[BUFFER_SIZE];
    while (1) {
        ssize_t recv_len = recv(client_socket, buffer, sizeof(buffer), 0);
        if (recv_len <= 0) {
            // client closed or error
            break;
        }
        char *eofPos = strstr(buffer, "<EOF>");
        if (eofPos) {
            size_t data_len = (size_t)(eofPos - buffer);
            fwrite(buffer, 1, data_len, uploaded);
            break;
        } else {
            fwrite(buffer, 1, recv_len, uploaded);
        }
    }
    fclose(uploaded);

    // Perform the merge
    int conflict = merge_files(server_file, uploaded_file, merged_file);
    if (conflict == -1) {
        const char *error_msg = "Error merging files.\n";
        send(client_socket, error_msg, strlen(error_msg), 0);
    } else if (conflict == 1) {
        // If there's a conflict, we keep 'merged_...' file
        char conflict_msg[BUFFER_SIZE*2];
        snprintf(conflict_msg, sizeof(conflict_msg),
                 "Conflicts detected. Please review '%s' and resolve conflicts.\n",
                 merged_file);
        send(client_socket, conflict_msg, strlen(conflict_msg), 0);
    } else {
        // No conflict => rename merged file to original
        rename(merged_file, server_file);
        const char *success_msg = "File uploaded and merged successfully.\n";
        send(client_socket, success_msg, strlen(success_msg), 0);
    }

    // Remove temporary file
    remove(uploaded_file);

    // Unlock the file so others can download it
    pthread_mutex_lock(&g_fileLockMutex);
    unlock_file(filename);
    pthread_mutex_unlock(&g_fileLockMutex);
}

/**
 * The client handler (thread function).
 * Receives commands from the client: list, download <file>, upload <file>, exit, etc.
 */
void *handle_client(void *client_socket_ptr) {
    int client_socket = *(int *)client_socket_ptr;
    free(client_socket_ptr);

    // Send welcome message
    const char *welcome_msg = "Welcome to the Collaborative Server!\n";
    send(client_socket, welcome_msg, strlen(welcome_msg), 0);

    char buffer[BUFFER_SIZE];
    while (1) {
        memset(buffer, 0, sizeof(buffer));
        int bytes_received = recv(client_socket, buffer, sizeof(buffer), 0);
        if (bytes_received <= 0) {
            printf("Client disconnected.\n");
            close(client_socket);
            pthread_exit(NULL);
        }
        buffer[bytes_received] = '\0';
        printf("Client: %s\n", buffer);

        if (strncmp(buffer, "list", 4) == 0) {
            send_file_list(client_socket);
        }
        else if (strncmp(buffer, "download", 8) == 0) {
            char *filename = buffer + 9;
            handle_file_download(client_socket, filename);
        }
        else if (strncmp(buffer, "upload", 6) == 0) {
            char *filename = buffer + 7;
            handle_file_upload_with_merge(client_socket, filename);
        }
        else if (strncmp(buffer, "exit", 4) == 0) {
            printf("Client requested exit.\n");
            close(client_socket);
            pthread_exit(NULL);
        }
        else {
            const char *error_msg = "Unknown command.\n";
            send(client_socket, error_msg, strlen(error_msg), 0);
        }
    }
}

/**
 * main:
 * 1) Initialize lock table.
 * 2) Create a socket, bind, listen on PORT 8080.
 * 3) Accept new clients and spawn a thread (handle_client).
 */
int main() {
    init_file_locks();

    int server_fd;
    struct sockaddr_in address;
    socklen_t addrlen = sizeof(address);

    // Create socket
    if ((server_fd = socket(AF_INET, SOCK_STREAM, 0)) == 0) {
        perror("Socket failed");
        exit(EXIT_FAILURE);
    }

    // (Optional) setsockopt => SO_REUSEADDR
    int opt = 1;
    if (setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
        perror("setsockopt(SO_REUSEADDR) failed");
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    address.sin_family = AF_INET;
    address.sin_addr.s_addr = INADDR_ANY;
    address.sin_port = htons(PORT);

    // Bind
    if (bind(server_fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        perror("Bind failed");
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    // Listen
    if (listen(server_fd, 10) < 0) {
        perror("Listen failed");
        close(server_fd);
        exit(EXIT_FAILURE);
    }

    printf("Server running on port %d\n", PORT);

    // Accept loop
    while (1) {
        int *client_socket_ptr = malloc(sizeof(int));
        if ((*client_socket_ptr = accept(server_fd, (struct sockaddr *)&address, &addrlen)) < 0) {
            perror("Accept failed");
            free(client_socket_ptr);
            continue;
        }
        printf("New client connected.\n");

        pthread_t thread_id;
        if (pthread_create(&thread_id, NULL, handle_client, client_socket_ptr) != 0) {
            perror("Thread creation failed");
            close(*client_socket_ptr);
            free(client_socket_ptr);
        }
        pthread_detach(thread_id); // or pthread_join, depending on design
    }

    close(server_fd);
    return 0;
}
