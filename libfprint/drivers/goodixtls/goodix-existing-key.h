/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <openssl/crypto.h>
#include <openssl/ssl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GOODIX_EXISTING_CREDENTIALS_DATA "goodix55x4-existing-credentials"
#define GOODIX_EXISTING_CREDENTIALS_ENV "GOODIX55X4_CREDENTIALS_FILE"

typedef struct
{
  guint8 key[32];
  guint8 status[32];
} GoodixExistingCredentials;

static inline void
goodix_existing_credentials_free (gpointer data)
{
  if (data)
    {
      OPENSSL_cleanse (data, sizeof (GoodixExistingCredentials));
      g_free (data);
    }
}

/* Binary format: 32 raw TLS-PSK bytes, then 32 bytes from selector bb020007.
 * Read the opened descriptor after checking it: no symlinks, special files,
 * shared permissions, unexpected owners, truncation, or trailing bytes. */
static inline gboolean
goodix_existing_credentials_load (const char *path,
                                  GoodixExistingCredentials **out,
                                  GError **error)
{
  int fd;
  struct stat st;
  guint8 bytes[65] = {0};
  gsize used = 0;
  gboolean valid = FALSE;

  *out = NULL;
  if (!path || !g_path_is_absolute (path))
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                           "Existing-key credential path must be absolute");
      return FALSE;
    }
  fd = open (path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    {
      g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                           "Cannot open protected existing-key credential file");
      return FALSE;
    }
  if (fstat (fd, &st) < 0 || !S_ISREG (st.st_mode) ||
      (st.st_mode & (S_IRWXG | S_IRWXO)) != 0 ||
      (st.st_uid != geteuid () && st.st_uid != 0) ||
      st.st_size != sizeof (GoodixExistingCredentials))
    goto done;

  while (used < sizeof (bytes))
    {
      ssize_t n = read (fd, bytes + used, sizeof (bytes) - used);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        goto done;
      if (n == 0)
        break;
      used += n;
    }
  if (used == sizeof (GoodixExistingCredentials))
    {
      *out = g_new (GoodixExistingCredentials, 1);
      memcpy (*out, bytes, sizeof (GoodixExistingCredentials));
      valid = TRUE;
    }

done:
  close (fd);
  OPENSSL_cleanse (bytes, sizeof (bytes));
  if (!valid)
    g_set_error_literal (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                         "Existing-key credentials must be a private, owned regular file containing exactly 64 bytes");
  return valid;
}

/* Shared by the real driver and native TLS tests. Credentials are bound to
 * this SSL object, never global. No configured credentials preserves the
 * upstream community-key behavior. A configured file error never gets here. */
static inline unsigned int
goodix_existing_psk_callback (SSL *ssl,
                              const char *identity,
                              unsigned char *psk,
                              unsigned int capacity)
{
  const GoodixExistingCredentials *credentials = SSL_get_app_data (ssl);
  (void) identity;
  if (capacity < 32)
    return 0;
  if (credentials)
    memcpy (psk, credentials->key, 32);
  else
    memset (psk, 0, 32);
  return 32;
}
