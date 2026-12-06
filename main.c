#include "mongoose.h"

#include <ctype.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_NAME_LEN 128
#define MAX_PHONE_LEN 64
#define MAX_EMAIL_LEN 128
#define DATA_FILE "contacts.dat"
#define LISTEN_URL "https://0.0.0.0:443"

typedef struct Contact {
  char name[MAX_NAME_LEN];
  char phone[MAX_PHONE_LEN];
  char email[MAX_EMAIL_LEN];
} Contact;

typedef struct BSTNode {
  Contact data;
  struct BSTNode *left;
  struct BSTNode *right;
} BSTNode;

static BSTNode *g_root = NULL;
static struct mg_str s_tls_cert = {NULL, 0};
static struct mg_str s_tls_key = {NULL, 0};
static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
  (void) sig;
  g_running = 0;
}

/* Case-insensitive ASCII string comparison for alphabetical BST ordering. */
static int ci_strcmp(const char *a, const char *b) {
  while (*a != '\0' && *b != '\0') {
    int ca = tolower((unsigned char) *a);
    int cb = tolower((unsigned char) *b);
    if (ca != cb) return ca - cb;
    a++;
    b++;
  }
  return tolower((unsigned char) *a) - tolower((unsigned char) *b);
}

/* Case-insensitive substring match for optional list filtering. */
static bool ci_contains(const char *haystack, const char *needle) {
  if (needle == NULL || needle[0] == '\0') return true;
  size_t nlen = strlen(needle);
  for (const char *p = haystack; *p != '\0'; p++) {
    size_t i = 0;
    while (i < nlen && p[i] != '\0' &&
           tolower((unsigned char) p[i]) == tolower((unsigned char) needle[i])) {
      i++;
    }
    if (i == nlen) return true;
  }
  return false;
}

/* Trims leading and trailing whitespace in place. */
static void trim_inplace(char *s) {
  if (s == NULL) return;
  char *start = s;
  while (*start != '\0' && isspace((unsigned char) *start)) start++;
  if (start != s) memmove(s, start, strlen(start) + 1);
  size_t len = strlen(s);
  while (len > 0 && isspace((unsigned char) s[len - 1])) {
    s[--len] = '\0';
  }
}

static BSTNode *bst_create_node(const Contact *c) {
  BSTNode *node = (BSTNode *) calloc(1, sizeof(BSTNode));
  if (node == NULL) return NULL;
  node->data = *c;
  node->left = NULL;
  node->right = NULL;
  return node;
}

/* Inserts a contact into the BST sorted alphabetically by name (case-insensitive). */
static bool bst_insert(BSTNode **root, const Contact *c) {
  if (*root == NULL) {
    *root = bst_create_node(c);
    return *root != NULL;
  }
  int cmp = ci_strcmp(c->name, (*root)->data.name);
  if (cmp < 0) {
    return bst_insert(&(*root)->left, c);
  } else if (cmp > 0) {
    return bst_insert(&(*root)->right, c);
  }
  /* Duplicate name: update existing record fields. */
  (*root)->data = *c;
  return true;
}

/* Searches the BST for an exact contact name (case-insensitive). */
static BSTNode *bst_search(BSTNode *root, const char *name) {
  BSTNode *curr = root;
  while (curr != NULL) {
    int cmp = ci_strcmp(name, curr->data.name);
    if (cmp == 0) return curr;
    curr = (cmp < 0) ? curr->left : curr->right;
  }
  return NULL;
}

static BSTNode *bst_min_node(BSTNode *node) {
  BSTNode *curr = node;
  while (curr != NULL && curr->left != NULL) {
    curr = curr->left;
  }
  return curr;
}

/* Deletes a contact by name, handling 0, 1, and 2 children cases. */
static BSTNode *bst_delete(BSTNode *root, const char *name, bool *deleted) {
  if (root == NULL) return NULL;

  int cmp = ci_strcmp(name, root->data.name);
  if (cmp < 0) {
    root->left = bst_delete(root->left, name, deleted);
  } else if (cmp > 0) {
    root->right = bst_delete(root->right, name, deleted);
  } else {
    *deleted = true;
    /* Case 1: 0 children (leaf) */
    if (root->left == NULL && root->right == NULL) {
      free(root);
      return NULL;
    }
    /* Case 2: 1 child */
    if (root->left == NULL) {
      BSTNode *right_child = root->right;
      free(root);
      return right_child;
    }
    if (root->right == NULL) {
      BSTNode *left_child = root->left;
      free(root);
      return left_child;
    }
    /* Case 3: 2 children -> replace with inorder successor */
    BSTNode *succ = bst_min_node(root->right);
    root->data = succ->data;
    bool dummy = false;
    root->right = bst_delete(root->right, succ->data.name, &dummy);
  }
  return root;
}

/* Inorder traversal appending sorted contacts as JSON objects. */
static void bst_inorder_json(BSTNode *root, struct mg_iobuf *io,
                             const char *filter_q, size_t *count) {
  if (root == NULL) return;
  bst_inorder_json(root->left, io, filter_q, count);

  bool matches = (filter_q == NULL || filter_q[0] == '\0') ||
                 ci_contains(root->data.name, filter_q) ||
                 ci_contains(root->data.phone, filter_q) ||
                 ci_contains(root->data.email, filter_q);
  if (matches) {
    mg_xprintf(mg_pfn_iobuf, io, "%s{%m:%m,%m:%m,%m:%m}",
               (*count > 0 ? "," : ""), MG_ESC("name"), MG_ESC(root->data.name),
               MG_ESC("phone"), MG_ESC(root->data.phone), MG_ESC("email"),
               MG_ESC(root->data.email));
    (*count)++;
  }

  bst_inorder_json(root->right, io, filter_q, count);
}

static size_t bst_count_nodes(BSTNode *root) {
  if (root == NULL) return 0;
  return 1 + bst_count_nodes(root->left) + bst_count_nodes(root->right);
}

static void bst_free(BSTNode *root) {
  if (root == NULL) return;
  bst_free(root->left);
  bst_free(root->right);
  free(root);
}

/* Preorder write preserves the BST topology across restarts. */
static bool save_preorder(BSTNode *root, FILE *fp) {
  if (root == NULL) return true;
  if (fwrite(&root->data, sizeof(Contact), 1, fp) != 1) return false;
  if (!save_preorder(root->left, fp)) return false;
  if (!save_preorder(root->right, fp)) return false;
  return true;
}

static bool save_contacts(BSTNode *root) {
  FILE *fp = fopen(DATA_FILE, "wb");
  if (fp == NULL) return false;
  bool ok = save_preorder(root, fp);
  if (fclose(fp) != 0) ok = false;
  return ok;
}

static size_t load_contacts(BSTNode **root) {
  FILE *fp = fopen(DATA_FILE, "rb");
  if (fp == NULL) return 0;

  Contact c;
  size_t loaded = 0;
  while (fread(&c, sizeof(Contact), 1, fp) == 1) {
    c.name[MAX_NAME_LEN - 1] = '\0';
    c.phone[MAX_PHONE_LEN - 1] = '\0';
    c.email[MAX_EMAIL_LEN - 1] = '\0';
    trim_inplace(c.name);
    trim_inplace(c.phone);
    trim_inplace(c.email);
    if (c.name[0] != '\0' && bst_insert(root, &c)) {
      loaded++;
    }
  }
  fclose(fp);
  return loaded;
}

static void extract_field(struct mg_http_message *hm, const char *json_path,
                          const char *form_key, char *out, size_t out_size) {
  out[0] = '\0';
  char *val = mg_json_get_str(hm->body, json_path);
  if (val != NULL) {
    snprintf(out, out_size, "%s", val);
    mg_free(val);
  } else {
    mg_http_get_var(&hm->body, form_key, out, out_size);
  }
  trim_inplace(out);
}

static void handle_list_contacts(struct mg_connection *c,
                                 struct mg_http_message *hm) {
  char qbuf[MAX_NAME_LEN] = {0};
  mg_http_get_var(&hm->query, "q", qbuf, sizeof(qbuf));
  trim_inplace(qbuf);

  struct mg_iobuf io;
  mg_iobuf_init(&io, 0, 256);
  size_t shown = 0;
  bst_inorder_json(g_root, &io, qbuf, &shown);
  size_t total = bst_count_nodes(g_root);

  mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                "{\"contacts\":[%.*s],\"count\":%lu,\"total\":%lu}",
                (int) io.len, io.buf ? (char *) io.buf : "",
                (unsigned long) shown, (unsigned long) total);
  mg_iobuf_free(&io);
}

static void handle_search_contact(struct mg_connection *c,
                                  struct mg_http_message *hm) {
  char name[MAX_NAME_LEN] = {0};
  mg_http_get_var(&hm->query, "name", name, sizeof(name));
  trim_inplace(name);

  if (name[0] == '\0') {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"found\":false,\"error\":%m}",
                  MG_ESC("Query parameter 'name' is required"));
    return;
  }

  BSTNode *node = bst_search(g_root, name);
  if (node == NULL) {
    mg_http_reply(c, 404, "Content-Type: application/json\r\n",
                  "{\"found\":false,\"error\":%m}",
                  MG_ESC("Contact not found"));
    return;
  }

  mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                "{\"found\":true,\"contact\":{\"name\":%m,\"phone\":%m,\"email\":%m}}",
                MG_ESC(node->data.name), MG_ESC(node->data.phone),
                MG_ESC(node->data.email));
}

static void handle_add_contact(struct mg_connection *c,
                               struct mg_http_message *hm) {
  Contact contact;
  memset(&contact, 0, sizeof(contact));
  extract_field(hm, "$.name", "name", contact.name, sizeof(contact.name));
  extract_field(hm, "$.phone", "phone", contact.phone, sizeof(contact.phone));
  extract_field(hm, "$.email", "email", contact.email, sizeof(contact.email));

  if (contact.name[0] == '\0') {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"error\":%m}", MG_ESC("Contact name is required"));
    return;
  }

  if (bst_search(g_root, contact.name) != NULL) {
    mg_http_reply(c, 409, "Content-Type: application/json\r\n",
                  "{\"error\":%m}",
                  MG_ESC("A contact with this name already exists"));
    return;
  }

  if (!bst_insert(&g_root, &contact)) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":%m}", MG_ESC("Failed to allocate contact node"));
    return;
  }

  if (!save_contacts(g_root)) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"error\":%m}", MG_ESC("Failed to persist contacts.dat"));
    return;
  }

  mg_http_reply(c, 201, "Content-Type: application/json\r\n",
                "{\"created\":true,\"contact\":{\"name\":%m,\"phone\":%m,\"email\":%m}}",
                MG_ESC(contact.name), MG_ESC(contact.phone),
                MG_ESC(contact.email));
}

static void handle_delete_contact(struct mg_connection *c,
                                  struct mg_http_message *hm) {
  char name[MAX_NAME_LEN] = {0};
  mg_http_get_var(&hm->query, "name", name, sizeof(name));
  trim_inplace(name);

  if (name[0] == '\0' && hm->body.len > 0) {
    extract_field(hm, "$.name", "name", name, sizeof(name));
  }

  if (name[0] == '\0') {
    mg_http_reply(c, 400, "Content-Type: application/json\r\n",
                  "{\"deleted\":false,\"error\":%m}",
                  MG_ESC("Contact 'name' is required"));
    return;
  }

  bool deleted = false;
  g_root = bst_delete(g_root, name, &deleted);
  if (!deleted) {
    mg_http_reply(c, 404, "Content-Type: application/json\r\n",
                  "{\"deleted\":false,\"error\":%m}",
                  MG_ESC("Contact not found"));
    return;
  }

  if (!save_contacts(g_root)) {
    mg_http_reply(c, 500, "Content-Type: application/json\r\n",
                  "{\"deleted\":true,\"error\":%m}",
                  MG_ESC("Deleted in memory, but failed to write contacts.dat"));
    return;
  }

  mg_http_reply(c, 200, "Content-Type: application/json\r\n",
                "{\"deleted\":true,\"name\":%m}", MG_ESC(name));
}

static void ev_handler(struct mg_connection *c, int ev, void *ev_data) {
  if (ev == MG_EV_ACCEPT && c->fn_data != NULL) {
    struct mg_tls_opts opts = {
        .cert = s_tls_cert,
        .key = s_tls_key,
    };
    mg_tls_init(c, &opts);
  } else if (ev == MG_EV_HTTP_MSG) {
    struct mg_http_message *hm = (struct mg_http_message *) ev_data;

    if (mg_match(hm->uri, mg_str("/"), NULL) ||
        mg_match(hm->uri, mg_str("/index.html"), NULL)) {
      if (mg_strcasecmp(hm->method, mg_str("GET")) == 0) {
        struct mg_http_serve_opts opts = {0};
        mg_http_serve_file(c, hm, "index.html", &opts);
      } else {
        mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                      "{\"error\":\"Method not allowed\"}");
      }
    } else if (mg_match(hm->uri, mg_str("/api/contacts"), NULL)) {
      if (mg_strcasecmp(hm->method, mg_str("GET")) == 0) {
        handle_list_contacts(c, hm);
      } else if (mg_strcasecmp(hm->method, mg_str("POST")) == 0) {
        handle_add_contact(c, hm);
      } else if (mg_strcasecmp(hm->method, mg_str("DELETE")) == 0) {
        handle_delete_contact(c, hm);
      } else {
        mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                      "{\"error\":\"Method not allowed\"}");
      }
    } else if (mg_match(hm->uri, mg_str("/api/contacts/search"), NULL)) {
      if (mg_strcasecmp(hm->method, mg_str("GET")) == 0) {
        handle_search_contact(c, hm);
      } else {
        mg_http_reply(c, 405, "Content-Type: application/json\r\n",
                      "{\"error\":\"Method not allowed\"}");
      }
    } else {
      mg_http_reply(c, 404, "Content-Type: application/json\r\n",
                    "{\"error\":\"Not found\"}");
    }
  }
}

int main(void) {
  signal(SIGINT, handle_signal);
  signal(SIGTERM, handle_signal);

  const char *port_env = getenv("PORT");
  bool use_tls = (port_env == NULL || port_env[0] == '\0');
  char listen_url[128];

  if (use_tls) {
    s_tls_cert = mg_file_read(&mg_fs_posix, "cert.pem");
    s_tls_key = mg_file_read(&mg_fs_posix, "key.pem");
    if (s_tls_cert.buf == NULL || s_tls_key.buf == NULL) {
      fprintf(stderr, "Error: Could not read cert.pem or key.pem\n");
      mg_free(s_tls_cert.buf);
      mg_free(s_tls_key.buf);
      return 1;
    }
    snprintf(listen_url, sizeof(listen_url), "%s", LISTEN_URL);
  } else {
    char *endptr = NULL;
    long port = strtol(port_env, &endptr, 10);
    if (endptr == port_env || *endptr != '\0' || port <= 0 || port > 65535) {
      fprintf(stderr, "Error: Invalid PORT environment variable: %s\n",
              port_env);
      return 1;
    }
    snprintf(listen_url, sizeof(listen_url), "http://0.0.0.0:%ld", port);
  }

  size_t loaded = load_contacts(&g_root);
  printf("Loaded %lu contact(s) from %s\n", (unsigned long) loaded, DATA_FILE);
  fflush(stdout);

  struct mg_mgr mgr;
  mg_mgr_init(&mgr);

  /* Pass non-NULL fn_data when TLS is enabled so MG_EV_ACCEPT initializes TLS. */
  struct mg_connection *lc = mg_http_listen(
      &mgr, listen_url, ev_handler, use_tls ? (void *) 1 : NULL);
  if (lc == NULL) {
    fprintf(stderr, "Error: Failed to listen on %s\n", listen_url);
    mg_mgr_free(&mgr);
    mg_free(s_tls_cert.buf);
    mg_free(s_tls_key.buf);
    bst_free(g_root);
    return 1;
  }

  if (use_tls) {
    printf("Contact Management System running at https://contactbst.com (port 443)\n");
  } else {
    printf("Contact Management System running at %s\n", listen_url);
  }
  fflush(stdout);

  while (g_running) {
    mg_mgr_poll(&mgr, 200);
  }

  mg_mgr_free(&mgr);
  mg_free(s_tls_cert.buf);
  mg_free(s_tls_key.buf);
  bst_free(g_root);
  return 0;
}
