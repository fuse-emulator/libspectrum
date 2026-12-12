/* mmc.c: unit tests for the MMC/SD card emulation
   Copyright (c) 2026 Philip Kendall
   Copyright (c) 2026 Vic Chwe

   This program is free software; you can redistribute it and/or modify
   it under the terms of the GNU General Public License as published by
   the Free Software Foundation; either version 2 of the License, or
   (at your option) any later version.

   This program is distributed in the hope that it will be useful,
   but WITHOUT ANY WARRANTY; without even the implied warranty of
   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
   GNU General Public License for more details.

   You should have received a copy of the GNU General Public License along
   with this program; if not, write to the Free Software Foundation, Inc.,
   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

*/

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "common.h"
#include "internals.h"
#include "test.h"

/* R1 status bits (see section 7.3.2.1 of the SD specification) */
#define TEST_R1_IN_IDLE_STATE   0x01 /* 00000001 */
#define TEST_R1_ERASE_RESET     0x02 /* 00000010 */
#define TEST_R1_ILLEGAL_COMMAND 0x04 /* 00000100 */
#define TEST_R1_ERASE_SEQ_ERROR 0x10 /* 00010000 */
#define TEST_R1_PARAMETER_ERROR 0x40 /* 01000000 */

/* Data control tokens (see section 7.3.3 of the SD specification) */
#define TEST_TOKEN_START_BLOCK      0xfe /* 11111110 */
#define TEST_TOKEN_START_MBWR_BLOCK 0xfc /* 11111100 */
#define TEST_TOKEN_STOP_TRAN        0xfd /* 11111101 */

/* R1 status bits */
#define TEST_R1_ILLEGAL_COMMAND 0x04
#define TEST_R1_PARAMETER_ERROR 0x40

/* Data response tokens */
#define TEST_DATA_RESPONSE_ACCEPTED     0x05 /* 0101: data accepted */
#define TEST_DATA_RESPONSE_WRITE_ERROR  0x0d /* 1101: data rejected, write error */

/* Data error tokens */
#define TEST_DATA_ERROR_OUT_OF_RANGE 0x08

/* The emulation never computes a real CRC: every data packet ends with
   two zero bytes */
#define TEST_CRC_BYTES 2

/* The block length used throughout: the card always uses 512 byte
   sectors */
#define TEST_BLOCK_LENGTH 512

/* The fill byte used for sector n by mmc_test_image_create with a
   pattern (every sector has a distinct, nonzero except for sector 0,
   fill so reads can be told apart) */
#define TEST_SECTOR_FILL( n ) ( (libspectrum_byte)( ( n ) & 0xff ) )

/* The fill byte the write tests use for sector n; distinct from
   TEST_SECTOR_FILL( n ) so a successful write can be told from the
   pristine image contents */
#define TEST_WRITE_FILL( n ) ( (libspectrum_byte)( ( ( n ) & 0xff ) ^ 0xa5 ) )

enum mmc_spi_command {
  GO_IDLE_STATE = 0,
  SEND_IF_COND = 8,
  SEND_CSD = 9,
  SEND_CID = 10,
  STOP_TRANSMISSION = 12,
  SET_BLOCKLEN = 16,
  READ_SINGLE_BLOCK = 17,
  READ_MULTIPLE_BLOCK = 18,
  WRITE_BLOCK = 24,
  WRITE_MULTIPLE_BLOCK = 25,
  ERASE_WR_BLK_START = 32,
  ERASE_WR_BLK_END = 33,
  ERASE = 38,
  APP_CMD = 55,
  READ_OCR = 58,
  CRC_ON_OFF = 59
};

/* The SD_SEND_OP_COND application command */
#define ACMD_SD_SEND_OP_COND 41

/* A deliberately unimplemented application command */
#define ACMD_SD_STATUS 13

/* A command the emulation does not implement */
#define UNIMPLEMENTED_COMMAND 7

/* The smallest card the emulation accepts */
#define TEST_MINIMUM_SECTORS 1024

/* Helpers */

/* The SPI mode command sequence: command byte, 4 argument bytes and a
   CRC byte. Returns the first response byte. */
static libspectrum_byte
mmc_command( libspectrum_mmc_card *card, enum mmc_spi_command command,
             libspectrum_dword argument )
{
  int shift;

  libspectrum_mmc_write( card, 0x40 | command );
  for( shift = 24; shift >= 0; shift -= 8 )
    libspectrum_mmc_write( card, ( argument >> shift ) & 0xff );
  libspectrum_mmc_write( card, 0xff ); /* CRC, which is ignored */

  return libspectrum_mmc_read( card );
}

/* Read `length` bytes from the card and check they all equal `value` */
static int
mmc_read_matches( libspectrum_mmc_card *card, size_t length,
                  libspectrum_byte value )
{
  size_t i;

  for( i = 0; i < length; i++ ) {
    if( libspectrum_mmc_read( card ) != value ) return 0;
  }

  return 1;
}

/* Read and validate a data packet: a start block token, 512 data bytes
   and two zero CRC bytes */
static int
mmc_read_packet( libspectrum_mmc_card *card, libspectrum_byte fill )
{
  return libspectrum_mmc_read( card ) == TEST_TOKEN_START_BLOCK &&
         mmc_read_matches( card, TEST_BLOCK_LENGTH, fill ) &&
         mmc_read_matches( card, TEST_CRC_BYTES, 0x00 );
}

/* Send a complete single block write data packet: the start block
   token, 512 data bytes and two CRC bytes */
static void
mmc_send_write_data( libspectrum_mmc_card *card, libspectrum_byte fill )
{
  size_t i;

  libspectrum_mmc_write( card, TEST_TOKEN_START_BLOCK );
  for( i = 0; i < TEST_BLOCK_LENGTH; i++ )
    libspectrum_mmc_write( card, fill );
  libspectrum_mmc_write( card, 0x00 ); /* CRC */
  libspectrum_mmc_write( card, 0x00 ); /* CRC */
}

/* The CMD8/ACMD41 initialisation sequence. Returns non-zero on failure. */
static int
mmc_initialise( libspectrum_mmc_card *card )
{
  int i;

  libspectrum_mmc_reset( card );

  /* CMD8 SEND_IF_COND: VHS = 2.7-3.6V, check pattern 0xaa */
  /* expected response R7: 0:R1;1-2:flags;3:Vecho;4:PatternEcho */
  /* 0x01, CmdVer, 0x00, echo VHS (0x01), echo pattern (0xAA) */
  if( mmc_command( card, SEND_IF_COND, 0x000001aa ) != TEST_R1_IN_IDLE_STATE )
    return 1;
  for( i = 0; i < 4; i++ ) libspectrum_mmc_read( card );
  /* CMD55 APP_CMD; R1 response: 0x01 In Idle State */
  /* ACMD41 SD_SEND_OP_COND; HostCapacitySupport = 1; */
  /*     R1 response: 0x00 Success/Ready (can be: 0x00, 0x01, 0x05) */
  return mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
         mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) != 0x00;
}

/* Create a minimal HDF image for the MMC tests. The card has
   `cylinders' x `heads' x `sectors' sectors of `hdf_flags' sized
   sectors (bit 0 set means 256 byte sectors). If fill_with_pattern is
   non-zero, sector n is filled with TEST_SECTOR_FILL( n ), otherwise
   the card reads back as zeros. The file is removed again if anything
   fails. */
static test_return_t
mmc_test_image_create( const char *filename, int cylinders, int heads,
                       int sectors, int hdf_flags, int fill_with_pattern )
{
  libspectrum_hdf_header header;
  libspectrum_byte sector[ TEST_BLOCK_LENGTH ];
  libspectrum_dword total_sectors = (libspectrum_dword)cylinders * heads *
    sectors;
  libspectrum_dword i;
  FILE *file;
  int fd, flags = O_WRONLY | O_CREAT | O_EXCL;

  /* Avoid overwriting an existing file, without relying on C11 fopen
     modes that older Windows runtimes do not support. */
#ifdef O_BINARY
  flags |= O_BINARY;
#endif

  fd = open( filename, flags, 0600 );
  if( fd < 0 ) {
    fprintf( stderr, "%s: unable to create %s: %s\n",
             progname, filename, strerror( errno ) );
    return TEST_INCOMPLETE;
  }

  file = fdopen( fd, "wb" );
  if( !file ) {
    fprintf( stderr, "%s: unable to open stream for %s: %s\n",
             progname, filename, strerror( errno ) );
    close( fd );
    return TEST_INCOMPLETE;
  }

  memset( &header, 0, sizeof( header ) );
  memcpy( header.signature, "RS-IDE", 6 );
  header.id = 0x1a;
  header.flags = hdf_flags;
  header.datastart_low = sizeof( header );

  /* Drive geometry in the drive identity block, stored little-endian
     word by word (see libspectrum_ide_insert_into_drive) */
  header.drive_identity[ 2 ] = cylinders & 0xff;
  header.drive_identity[ 3 ] = ( cylinders >> 8 ) & 0xff;
  header.drive_identity[ 6 ] = heads & 0xff;
  header.drive_identity[ 7 ] = ( heads >> 8 ) & 0xff;
  header.drive_identity[ 12 ] = sectors & 0xff;
  header.drive_identity[ 13 ] = ( sectors >> 8 ) & 0xff;

  if( fwrite( &header, 1, sizeof( header ), file ) != sizeof( header ) ) {
    fprintf( stderr, "%s: unable to write %s: %s\n",
             progname, filename, strerror( errno ) );
    fclose( file ); goto fail;
  }

  if( fill_with_pattern ) {
    for( i = 0; i < total_sectors; i++ ) {
      memset( sector, TEST_SECTOR_FILL( i ), sizeof( sector ) );
      if( fwrite( sector, 1, sizeof( sector ), file ) != sizeof( sector ) ) {
        fprintf( stderr, "%s: unable to write %s: %s\n",
                 progname, filename, strerror( errno ) );
        fclose( file ); goto fail;
      }
    }
  }

  if( fclose( file ) ) {
    fprintf( stderr, "%s: unable to close %s: %s\n",
             progname, filename, strerror( errno ) );
    goto fail;
  }

  return TEST_PASS;

fail:
  if( remove( filename ) ) {
    fprintf( stderr, "%s: unable to remove %s\n", progname, filename );
  }
  return TEST_INCOMPLETE;
}

/* Common test set up: create the card image, insert and initialise.
   Returns NULL if anything failed, in which case the caller must not
   continue. If fill_with_pattern is non-zero, sector n of the image is
   filled with TEST_SECTOR_FILL( n ), otherwise it reads back as
   zeros. */
static libspectrum_mmc_card *
mmc_test_setup( const char *filename, const char *test_name,
                int cylinders, int heads, int sectors, int hdf_flags,
                int fill_with_pattern )
{
  libspectrum_mmc_card *card;

  if( mmc_test_image_create( filename, cylinders, heads, sectors, hdf_flags,
                             fill_with_pattern ) != TEST_PASS )
    return NULL;

  card = libspectrum_mmc_alloc();
  if( !card ) {
    fprintf( stderr, "%s: %s: libspectrum_mmc_alloc failed\n",
             progname, test_name );
    return NULL;
  }

  if( libspectrum_mmc_insert( card, filename ) ) {
    fprintf( stderr, "%s: %s: unable to insert MMC image %s\n",
             progname, test_name, filename );
    libspectrum_mmc_free( card );
    return NULL;
  }

  if( mmc_initialise( card ) ) {
    fprintf( stderr, "%s: %s: unable to initialise MMC card\n",
             progname, test_name );
    libspectrum_mmc_free( card );
    return NULL;
  }

  return card;
}

/* Tear down the test card and remove the test image */
static test_return_t
mmc_test_teardown( libspectrum_mmc_card *card, const char *filename,
                   const char *test_name, int failed )
{
  test_return_t r = failed ? TEST_FAIL : TEST_PASS;

  if( failed )
    fprintf( stderr, "%s: %s failed\n", progname, test_name );

  if( card ) libspectrum_mmc_free( card );

  if( remove( filename ) ) {
    fprintf( stderr, "%s: %s: unable to remove %s\n",
             progname, test_name, filename );
    r = TEST_FAIL;
  }

  return r;
}

/* Out of range sector arguments must be rejected before any disk I/O
   occurs; in particular CMD24 must not enter the data token state */
test_return_t
mmc_high_bit_command_arguments( void )
{
  const char *filename = "test-mmc-dword.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename, "mmc_high_bit_command_arguments", 
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  int failed = 1;
  size_t i, j;
  /* Data Address (32-bit big-endian). Note: our test image has 1024 sectors */
  static const libspectrum_dword arguments[] = { 0x80000001, 0xffffffff };

  if( !card ) return TEST_INCOMPLETE;

  for( j = 0; j < sizeof( arguments ) / sizeof( arguments[0] ); j++ ) {
    libspectrum_dword argument = arguments[j];
    if( mmc_initialise( card ) ||
        mmc_command( card, READ_SINGLE_BLOCK, argument ) != 0x40 ||
        mmc_command( card, ERASE_WR_BLK_START, argument ) != 0x40 ||
        /* multiple BLK_START should be fine */
        mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0 ||
        /* multiple BLK_END should be fine, too */
        mmc_command( card, ERASE_WR_BLK_END, argument ) != 0x40 ||
        /* there is a problem here: CMD24 after CMD33 should set ERASE_RESET
         * status bit (Bit 1 in the R1 response) or ERASE_SEQ_ERROR (Bit 4),
         * so it will get 0x02 or 0x10 in R1 (and the write itself proceeds
         * normally) */
        mmc_command( card, WRITE_BLOCK, argument ) != 0x40 ) goto done;
    libspectrum_mmc_write( card, 0xfe );
    for( i = 0; i < 514; i++ ) libspectrum_mmc_write( card, 0 );
    if( libspectrum_mmc_read( card ) != 0xff ||
        libspectrum_mmc_dirty( card ) ) goto done;
  }

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_high_bit_command_arguments", failed );
}

/* Check that sector `sector' of the image file contains `length'
   repetitions of `fill' */
static int
mmc_file_sector_matches( const char *filename, libspectrum_dword sector,
                         libspectrum_byte fill )
{
  libspectrum_byte buffer[ TEST_BLOCK_LENGTH ];
  FILE *file;
  long position = sizeof( libspectrum_hdf_header ) +
    TEST_BLOCK_LENGTH * (long)sector;
  size_t i;
  int matches = 1;

  file = fopen( filename, "rb" );
  if( !file ) return 0;

  if( fseek( file, position, SEEK_SET ) ||
      fread( buffer, 1, sizeof( buffer ), file ) != sizeof( buffer ) ) {
    fclose( file );
    return 0;
  }
  fclose( file );

  for( i = 0; i < sizeof( buffer ); i++ ) {
    if( buffer[ i ] != fill ) { matches = 0; break; }
  }

  return matches;
}

/* Tests */

/* Inserting a non-existent image file must fail */
test_return_t
mmc_insert_missing_file_returns_error( void )
{
  const char *filename = "test-mmc-spi-missing.hdf";
  libspectrum_mmc_card *card;
  test_return_t r = TEST_FAIL;

  /* Make sure the file really does not exist */
  remove( filename );

  card = libspectrum_mmc_alloc();
  if( !card ) return TEST_INCOMPLETE;

  if( libspectrum_mmc_insert( card, filename ) !=
      LIBSPECTRUM_ERROR_UNKNOWN ) {
    fprintf( stderr, "%s: inserting missing file did not fail\n", progname );
    goto done;
  }

  /* The card must remain inert after the failed insert */
  if( libspectrum_mmc_dirty( card ) ||
      libspectrum_mmc_read( card ) != 0xff ) {
    fprintf( stderr, "%s: card not inert after failed insert\n", progname );
    goto done;
  }

  r = TEST_PASS;

done:
  libspectrum_mmc_free( card );
  return r;
}

/* Images with 256 byte sectors are not supported */
test_return_t
mmc_insert_rejects_256_byte_sectors( void )
{
  const char *filename = "test-mmc-spi-256.hdf";
  libspectrum_mmc_card *card;
  test_return_t r;

  if( mmc_test_image_create( filename, TEST_MINIMUM_SECTORS, 1, 1, 1,
                             0 ) != TEST_PASS )
    return TEST_INCOMPLETE;

  card = libspectrum_mmc_alloc();
  if( !card ) { remove( filename ); return TEST_INCOMPLETE; }

  r = libspectrum_mmc_insert( card, filename ) == LIBSPECTRUM_ERROR_UNKNOWN ?
    TEST_PASS : TEST_FAIL;

  if( r != TEST_PASS )
    fprintf( stderr, "%s: 256 byte sector image was accepted\n", progname );

  libspectrum_mmc_free( card );

  if( remove( filename ) ) {
    fprintf( stderr, "%s: unable to remove %s\n", progname, filename );
    r = TEST_FAIL;
  }

  return r;
}

/* Images whose sector count is not a multiple of 1024 are not
   supported */
test_return_t
mmc_insert_rejects_non_1024_sector_multiples( void )
{
  /* 512 and 1536 sectors: both leave a remainder when divided by 1024 */
  static const int geometries[] = { 512, 1536 };
  const char *filename = "test-mmc-spi-size.hdf";
  size_t i;
  test_return_t r = TEST_PASS;

  for( i = 0; i < sizeof( geometries ) / sizeof( geometries[0] ); i++ ) {
    libspectrum_mmc_card *card;

    if( mmc_test_image_create( filename, geometries[i], 1, 1, 0,
                               0 ) != TEST_PASS )
      return TEST_INCOMPLETE;

    card = libspectrum_mmc_alloc();
    if( !card ) { remove( filename ); return TEST_INCOMPLETE; }

    if( libspectrum_mmc_insert( card, filename ) !=
        LIBSPECTRUM_ERROR_UNKNOWN ) {
      fprintf( stderr, "%s: %d sector image was accepted\n",
               progname, geometries[i] );
      r = TEST_FAIL;
    }

    libspectrum_mmc_free( card );

    if( remove( filename ) ) {
      fprintf( stderr, "%s: unable to remove %s\n", progname, filename );
      r = TEST_FAIL;
    }

    if( r != TEST_PASS ) break;
  }

  return r;
}

/* Cards larger than the SDHC limit (C_SIZE >= 65375) are not
   supported */
test_return_t
mmc_insert_rejects_oversized_card( void )
{
  /* 65535 cylinders x 1024 heads x 1 sector = 65535 * 1024 sectors,
     giving C_SIZE = 65534, which is past the 65375 limit */
  const char *filename = "test-mmc-spi-huge.hdf";
  libspectrum_mmc_card *card;
  test_return_t r;

  if( mmc_test_image_create( filename, 65535, 1024, 1, 0,
                             0 ) != TEST_PASS )
    return TEST_INCOMPLETE;

  card = libspectrum_mmc_alloc();
  if( !card ) { remove( filename ); return TEST_INCOMPLETE; }

  r = libspectrum_mmc_insert( card, filename ) == LIBSPECTRUM_ERROR_UNKNOWN ?
    TEST_PASS : TEST_FAIL;

  if( r != TEST_PASS )
    fprintf( stderr, "%s: oversized card was accepted\n", progname );

  libspectrum_mmc_free( card );

  if( remove( filename ) ) {
    fprintf( stderr, "%s: unable to remove %s\n", progname, filename );
    r = TEST_FAIL;
  }

  return r;
}

/* A NULL filename simply ejects the (already empty) card */
test_return_t
mmc_insert_null_filename_leaves_card_inert( void )
{
  libspectrum_mmc_card *card = libspectrum_mmc_alloc();
  test_return_t r = TEST_FAIL;

  if( !card ) return TEST_INCOMPLETE;

  if( libspectrum_mmc_insert( card, NULL ) != LIBSPECTRUM_ERROR_NONE ) {
    fprintf( stderr, "%s: NULL insert returned an error\n", progname );
    goto done;
  }

  /* The card must be inert: writes are ignored, reads idle */
  libspectrum_mmc_write( card, 0x40 );
  if( libspectrum_mmc_read( card ) != 0xff || libspectrum_mmc_dirty( card ) ) {
    fprintf( stderr, "%s: card not inert after NULL insert\n", progname );
    goto done;
  }

  r = TEST_PASS;

done:
  libspectrum_mmc_free( card );
  return r;
}

/* With no card inserted, writes are ignored and reads idle */
test_return_t
mmc_uninserted_card_ignores_data( void )
{
  libspectrum_mmc_card *card = libspectrum_mmc_alloc();
  test_return_t r = TEST_FAIL;
  size_t i;

  if( !card ) return TEST_INCOMPLETE;

  /* Feed a complete command and a write data packet: none of it may
     produce a response or state */
  for( i = 0; i < 6; i++ ) libspectrum_mmc_write( card, 0xff );
  mmc_send_write_data( card, 0xff );

  if( libspectrum_mmc_read( card ) != 0xff ||
      !mmc_read_matches( card, 16, 0xff ) ||
      libspectrum_mmc_dirty( card ) ) {
    fprintf( stderr, "%s: uninserted card did not stay idle\n", progname );
    goto done;
  }

  r = TEST_PASS;

done:
  libspectrum_mmc_free( card );
  return r;
}

/* Bytes without a valid start bit/transmitter bit combination are
   ignored and do not disturb the command state machine */
test_return_t
mmc_invalid_command_bytes_are_ignored( void )
{
  const char *filename = "test-mmc-spi-parse.hdf";
  static const libspectrum_byte invalid_bytes[] = {
    0x00, 0x3f, 0x80, 0xbf, 0xc0, 0xff
  };
  libspectrum_mmc_card *card;
  size_t i;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_invalid_command_bytes_are_ignored",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* The checks below expect the card to be in idle state */
  libspectrum_mmc_reset( card );

  for( i = 0; i < sizeof( invalid_bytes ) / sizeof( invalid_bytes[0] ); i++ ) {

    /* Interleave the invalid bytes with a well formed command: the
       command must still be parsed correctly */
    libspectrum_mmc_write( card, invalid_bytes[i] );
    libspectrum_mmc_write( card, 0x40 | SEND_IF_COND );
    libspectrum_mmc_write( card, 0x00 );
    libspectrum_mmc_write( card, 0x00 );
    libspectrum_mmc_write( card, 0x01 );
    libspectrum_mmc_write( card, 0x5a );
    libspectrum_mmc_write( card, 0xff );

    if( libspectrum_mmc_read( card ) != TEST_R1_IN_IDLE_STATE ||
        libspectrum_mmc_read( card ) != 0x00 ||
        libspectrum_mmc_read( card ) != 0x00 ||
        libspectrum_mmc_read( card ) != 0x01 ||
        libspectrum_mmc_read( card ) != 0x5a ||
        libspectrum_mmc_read( card ) != 0xff ) goto done;
  }

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_invalid_command_bytes_are_ignored", failed );
}

/* CMD0 GO_IDLE_STATE sets the idle state bit and forgets any previous
   CMD8 */
test_return_t
mmc_go_idle_state_sets_idle_and_clears_cmd8( void )
{
  const char *filename = "test-mmc-spi-idle.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_go_idle_state_sets_idle_and_clears_cmd8",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* CMD0 while already initialised returns to idle state */
  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE )
    goto done;

  /* Repeated CMD0 keeps the card in idle state */
  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE )
    goto done;

  /* The card has forgotten the earlier CMD8, so ACMD41 with HCS = 1
     must not bring it out of idle state */
  if( mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) !=
        TEST_R1_IN_IDLE_STATE )
    goto done;

  /* The normal sequence still initialises the card */
  if( mmc_initialise( card ) ||
      mmc_command( card, SEND_CSD, 0 ) != 0x00 )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_go_idle_state_sets_idle_and_clears_cmd8",
                            failed );
}

/* CMD8 SEND_IF_COND echoes the check pattern back in an R7 response */
test_return_t
mmc_send_if_cond_echoes_check_pattern( void )
{
  const char *filename = "test-mmc-spi-ifcond.hdf";
  static const libspectrum_dword arguments[] = {
    0x00000000, 0x000001aa, 0x0000005a, 0x000000ff
  };
  libspectrum_mmc_card *card;
  size_t i;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_send_if_cond_echoes_check_pattern",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* The checks below expect the card to be in idle state */
  libspectrum_mmc_reset( card );

  for( i = 0; i < sizeof( arguments ) / sizeof( arguments[0] ); i++ ) {
    libspectrum_dword argument = arguments[i];
    libspectrum_dword expected = 0x00000100 | ( argument & 0xff );

    if( mmc_command( card, SEND_IF_COND, argument ) !=
        TEST_R1_IN_IDLE_STATE )
      goto done;

    if( libspectrum_mmc_read( card ) != ( ( expected >> 24 ) & 0xff ) ||
        libspectrum_mmc_read( card ) != ( ( expected >> 16 ) & 0xff ) ||
        libspectrum_mmc_read( card ) != ( ( expected >>  8 ) & 0xff ) ||
        libspectrum_mmc_read( card ) != ( ( expected       ) & 0xff ) ||
        libspectrum_mmc_read( card ) != 0xff )
      goto done;
  }

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_send_if_cond_echoes_check_pattern", failed );
}

/* ACMD41 SD_SEND_OP_COND only leaves idle state when both CMD8 has
   been issued and the HCS bit is set */
test_return_t
mmc_acmd41_initialisation_sequence_variants( void )
{
  const char *filename = "test-mmc-spi-acmd41.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_acmd41_initialisation_sequence_variants",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* The checks below expect the card to be in idle state */
  libspectrum_mmc_reset( card );

  /* HCS = 1 without a preceding CMD8: card stays in idle state */
  if( mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) !=
        TEST_R1_IN_IDLE_STATE )
    goto done;

  /* CMD8 issued, but HCS = 0: card stays in idle state */
  if( mmc_command( card, SEND_IF_COND, 0x000001aa ) !=
        TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, ACMD_SD_SEND_OP_COND, 0x00000000 ) !=
        TEST_R1_IN_IDLE_STATE )
    goto done;

  /* CMD8 issued and HCS = 1: the card initialises */
  if( mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) != 0x00 )
    goto done;

  /* And a second ACMD41 while ready stays ready */
  if( mmc_command( card, APP_CMD, 0 ) != 0x00 ||
      mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) != 0x00 )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_acmd41_initialisation_sequence_variants",
                            failed );
}

/* CMD41 without a preceding CMD55 is an unknown standard command */
test_return_t
mmc_acmd41_without_app_cmd_is_illegal( void )
{
  const char *filename = "test-mmc-spi-noacmd.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_acmd41_without_app_cmd_is_illegal",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* Return the card to idle state */
  libspectrum_mmc_reset( card );

  if( mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* The card recovers: a proper sequence still initialises it */
  if( mmc_initialise( card ) ) goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_acmd41_without_app_cmd_is_illegal", failed );
}

/* Unimplemented standard commands set the illegal command bit */
test_return_t
mmc_unknown_command_sets_illegal_flag( void )
{
  const char *filename = "test-mmc-spi-unknown.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_unknown_command_sets_illegal_flag",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* Return the card to idle state */
  libspectrum_mmc_reset( card );

  /* Unknown command while in idle state */
  if( mmc_command( card, UNIMPLEMENTED_COMMAND, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* Unknown command while initialised */
  if( mmc_initialise( card ) ||
      mmc_command( card, UNIMPLEMENTED_COMMAND, 0 ) !=
        TEST_R1_ILLEGAL_COMMAND )
    goto done;

  /* The card recovers and answers standard commands again */
  if( mmc_initialise( card ) ||
      mmc_command( card, SEND_CSD, 0 ) != 0x00 )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_unknown_command_sets_illegal_flag", failed );
}

/* CMD55 flags only the immediately following command as an application
   command */
test_return_t
mmc_app_cmd_prefix_only_affects_next_command( void )
{
  const char *filename = "test-mmc-spi-appcmd.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_app_cmd_prefix_only_affects_next_command",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* CMD55 followed by a standard command: the standard command is
     executed normally */
  if( mmc_command( card, APP_CMD, 0 ) != 0x00 ||
      mmc_command( card, READ_SINGLE_BLOCK, 5 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 5 ) ) )
    goto done;

  /* CMD55 followed by CMD55 followed by an application command: only
     the last CMD55 counts, so ACMD41 still initialises a card which
     has had CMD8 issued */
  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, SEND_IF_COND, 0x000001aa ) != TEST_R1_IN_IDLE_STATE )
    goto done;
  libspectrum_mmc_read( card ); libspectrum_mmc_read( card );
  libspectrum_mmc_read( card ); libspectrum_mmc_read( card );
  if( mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, ACMD_SD_SEND_OP_COND, 0x40000000 ) != 0x00 )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_app_cmd_prefix_only_affects_next_command",
                            failed );
}

/* Unimplemented application commands set the illegal command bit */
test_return_t
mmc_unimplemented_app_command_sets_illegal_flag( void )
{
  const char *filename = "test-mmc-spi-badacmd.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_unimplemented_app_command_sets_illegal_flag",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* Return the card to idle state */
  libspectrum_mmc_reset( card );

  if( mmc_command( card, APP_CMD, 0 ) != TEST_R1_IN_IDLE_STATE ||
      mmc_command( card, ACMD_SD_STATUS, 0 ) !=
        ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* The card recovers */
  if( mmc_initialise( card ) ) goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_unimplemented_app_command_sets_illegal_flag",
                            failed );
}

/* CMD58 READ_OCR reports an SDHC card with the power up status bit
   set, prefixed by the current R1 status */
test_return_t
mmc_read_ocr_reports_sdhc_status( void )
{
  const char *filename = "test-mmc-spi-ocr.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_read_ocr_reports_sdhc_status",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* READ_OCR works while the card is in idle state too */
  libspectrum_mmc_reset( card );
  if( mmc_command( card, READ_OCR, 0 ) != TEST_R1_IN_IDLE_STATE ||
      libspectrum_mmc_read( card ) != 0xc0 ||
      libspectrum_mmc_read( card ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0xff )
    goto done;

  /* Once initialised, the R1 prefix no longer has the idle bit */
  if( mmc_initialise( card ) ||
      mmc_command( card, READ_OCR, 0 ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0xc0 ||
      libspectrum_mmc_read( card ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0xff )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_read_ocr_reports_sdhc_status", failed );
}

/* CMD9 SEND_CSD and CMD10 SEND_CID are illegal while the card is in
   idle state */
test_return_t
mmc_send_csd_and_cid_require_init( void )
{
  const char *filename = "test-mmc-spi-csdidle.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_send_csd_and_cid_require_init",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  /* Return the card to idle state */
  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE )
    goto done;

  if( mmc_command( card, SEND_CSD, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* No data follows an illegal SEND_CSD */
  if( libspectrum_mmc_read( card ) != 0xff ) goto done;

  if( mmc_command( card, SEND_CID, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  if( libspectrum_mmc_read( card ) != 0xff ) goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_send_csd_and_cid_require_init", failed );
}

/* CMD9 SEND_CSD returns an SDHC style CSD describing the card */
test_return_t
mmc_send_csd_contents_1024_sectors( void )
{
  const char *filename = "test-mmc-spi-csd.hdf";
  libspectrum_mmc_card *card;
  /* C_SIZE for the minimum 1024 sector card is 0 */
  libspectrum_dword c_size = ( TEST_MINIMUM_SECTORS >> 10 ) - 1;
  static const libspectrum_byte csd[16] = {
    0x40, /* CSD_STRUCTURE version 2.0 */
    0x00, 0x00, 0x00,
    0x5b, /* CCC, high nibble */
    0x0d, /* CCC, low nibble | READ_BL_LEN = 9 (512 byte sectors) */
    0x00, /* C_SIZE, high bits */
    0x00, /* C_SIZE, low bits */
    0x00, /* C_SIZE */
    0x00, /* C_SIZE */
    0x7f, /* ERASE_BLK_EN | SECTOR_SIZE, high bits */
    0x80, /* SECTOR_SIZE, low bit */
    0x10, /* WRITE_BL_LEN, high bits */
    0x01, /* WRITE_BL_LEN, low bits */
    0x00,
    0x01, /* bit 0, not used, always 1 */
  };
  int failed = 1;
  size_t i;

  card = mmc_test_setup( filename, "mmc_send_csd_contents_1024_sectors",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, SEND_CSD, 0 ) != 0x00 ) goto done;

  if( libspectrum_mmc_read( card ) != TEST_TOKEN_START_BLOCK ) goto done;

  for( i = 0; i < 16; i++ ) {
    libspectrum_byte expected = csd[i];

    if( i == 8 ) expected = ( c_size >> 8 ) & 0xff;
    if( i == 9 ) expected = c_size & 0xff;

    if( libspectrum_mmc_read( card ) != expected ) goto done;
  }

  /* Zero CRC bytes, then the data line goes idle */
  if( !mmc_read_matches( card, TEST_CRC_BYTES, 0x00 ) ||
      libspectrum_mmc_read( card ) != 0xff )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_send_csd_contents_1024_sectors", failed );
}

/* The C_SIZE field of the CSD reflects the size of the image */
test_return_t
mmc_send_csd_reports_capacity_2048_sectors( void )
{
  const char *filename = "test-mmc-spi-csd2k.hdf";
  libspectrum_mmc_card *card;
  libspectrum_dword c_size;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_send_csd_reports_capacity_2048_sectors",
                         2 * TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  c_size = ( ( 2 * TEST_MINIMUM_SECTORS ) >> 10 ) - 1; /* = 1 */

  if( mmc_command( card, SEND_CSD, 0 ) != 0x00 ) goto done;

  if( libspectrum_mmc_read( card ) != TEST_TOKEN_START_BLOCK ) goto done;

  /* CSD_STRUCTURE version 2.0, zero fields, CCC and READ_BL_LEN,
     then the C_SIZE bytes */
  if( libspectrum_mmc_read( card ) != 0x40 ||
      !mmc_read_matches( card, 3, 0x00 ) ||
      libspectrum_mmc_read( card ) != 0x5b ||
      libspectrum_mmc_read( card ) != 0x0d ||
      !mmc_read_matches( card, 2, 0x00 ) )
    goto done;
  if( libspectrum_mmc_read( card ) != ( ( c_size >> 8 ) & 0xff ) ||
      libspectrum_mmc_read( card ) != ( c_size & 0xff ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_send_csd_reports_capacity_2048_sectors",
                            failed );
}

/* CMD10 SEND_CID returns the fixed CID the emulation provides */
test_return_t
mmc_send_cid_contents( void )
{
  const char *filename = "test-mmc-spi-cid.hdf";
  libspectrum_mmc_card *card;
  static const libspectrum_byte cid[16] = {
    0x00,
    ' ', ' ',      /* blank OID */
    'F', 'u', 's', 'e',
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, /* bit 0, not used, always 1 */
  };
  int failed = 1;
  size_t i;

  card = mmc_test_setup( filename, "mmc_send_cid_contents",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 0 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, SEND_CID, 0 ) != 0x00 ) goto done;

  if( libspectrum_mmc_read( card ) != TEST_TOKEN_START_BLOCK ) goto done;

  for( i = 0; i < 16; i++ ) {
    if( libspectrum_mmc_read( card ) != cid[i] ) goto done;
  }

  /* Zero CRC bytes, then the data line goes idle */
  if( !mmc_read_matches( card, TEST_CRC_BYTES, 0x00 ) ||
      libspectrum_mmc_read( card ) != 0xff )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename, "mmc_send_cid_contents", failed );
}

/* CMD17 READ_SINGLE_BLOCK returns exactly one data packet */
test_return_t
mmc_read_single_block_returns_sector( void )
{
  const char *filename = "test-mmc-spi-read.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_read_single_block_returns_sector",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, READ_SINGLE_BLOCK, 5 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 5 ) ) )
    goto done;

  /* No further data follows a single block read */
  if( !mmc_read_matches( card, 4, 0xff ) ) goto done;

  /* Reading the last sector of the card works too */
  if( mmc_command( card, READ_SINGLE_BLOCK, TEST_MINIMUM_SECTORS - 1 ) !=
        0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( TEST_MINIMUM_SECTORS - 1 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_read_single_block_returns_sector", failed );
}

/* CMD17 arguments beyond the end of the card are rejected */
test_return_t
mmc_read_single_block_rejects_out_of_range( void )
{
  const char *filename = "test-mmc-spi-readrange.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_read_single_block_rejects_out_of_range",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* The first sector past the end of the card */
  if( mmc_command( card, READ_SINGLE_BLOCK, TEST_MINIMUM_SECTORS ) !=
      TEST_R1_PARAMETER_ERROR )
    goto done;

  /* No data follows a rejected read */
  if( libspectrum_mmc_read( card ) != 0xff ) goto done;

  /* A wild high bit argument */
  if( mmc_command( card, READ_SINGLE_BLOCK, 0xffffffff ) !=
      TEST_R1_PARAMETER_ERROR )
    goto done;

  if( libspectrum_mmc_read( card ) != 0xff ) goto done;

  /* The card still works normally afterwards */
  if( mmc_command( card, READ_SINGLE_BLOCK, 0 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 0 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_read_single_block_rejects_out_of_range",
                            failed );
}

/* CMD17 is illegal while the card is in idle state */
test_return_t
mmc_read_single_block_requires_init( void )
{
  const char *filename = "test-mmc-spi-readidle.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_read_single_block_requires_init",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE )
    goto done;

  if( mmc_command( card, READ_SINGLE_BLOCK, 5 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* No data follows the rejected read */
  if( libspectrum_mmc_read( card ) != 0xff ) goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_read_single_block_requires_init", failed );
}

/* CMD24 WRITE_BLOCK stores data in the card, marks it dirty and
   reaches the image file once committed */
test_return_t
mmc_write_single_block_roundtrip_and_commit( void )
{
  const char *filename = "test-mmc-spi-write.hdf";
  libspectrum_mmc_card *card;
  const libspectrum_dword sector = 5;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_write_single_block_roundtrip_and_commit",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, WRITE_BLOCK, sector ) != 0x00 ) goto done;

  mmc_send_write_data( card, TEST_WRITE_FILL( sector ) );

  /* Data response token then the busy flag: the sector was accepted */
  if( libspectrum_mmc_read( card ) != TEST_DATA_RESPONSE_ACCEPTED ||
      libspectrum_mmc_read( card ) != 0x01 )
    goto done;

  /* The write has not reached the image file yet */
  if( !libspectrum_mmc_dirty( card ) ||
      !mmc_file_sector_matches( filename, sector,
                                TEST_SECTOR_FILL( sector ) ) )
    goto done;

  libspectrum_mmc_commit( card );

  if( libspectrum_mmc_dirty( card ) ) goto done;

  /* Ejecting the card closes the image file, flushing any cached
     writes to disk */
  libspectrum_mmc_eject( card );
  if( !mmc_file_sector_matches( filename, sector,
                                TEST_WRITE_FILL( sector ) ) )
    goto done;

  /* Re-insert the image: the data reads back through the card */
  if( libspectrum_mmc_insert( card, filename ) ) goto done;
  if( mmc_initialise( card ) ) goto done;
  if( mmc_command( card, READ_SINGLE_BLOCK, sector ) != 0x00 ||
      !mmc_read_packet( card, TEST_WRITE_FILL( sector ) ) )
    goto done;

  /* A second write to the same sector replaces the first */
  if( mmc_command( card, WRITE_BLOCK, sector ) != 0x00 ) goto done;
  mmc_send_write_data( card, TEST_SECTOR_FILL( sector + 1 ) );
  if( libspectrum_mmc_read( card ) != TEST_DATA_RESPONSE_ACCEPTED ||
      libspectrum_mmc_read( card ) != 0x01 )
    goto done;

  libspectrum_mmc_commit( card );
  libspectrum_mmc_eject( card );
  if( !mmc_file_sector_matches( filename, sector,
                                TEST_SECTOR_FILL( sector + 1 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_write_single_block_roundtrip_and_commit",
                            failed );
}

/* CMD24 is illegal while the card is in idle state and is rejected at
   the command stage; the card does not expect a data packet */
test_return_t
mmc_write_single_block_requires_init( void )
{
  const char *filename = "test-mmc-spi-writeidle.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_write_single_block_requires_init",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE )
    goto done;

  if( mmc_command( card, WRITE_BLOCK, 5 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* The card does not expect a data packet: any bytes sent are
     ignored and nothing is written */
  mmc_send_write_data( card, TEST_WRITE_FILL( 5 ) );

  if( libspectrum_mmc_read( card ) != 0xff ||
      libspectrum_mmc_dirty( card ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_write_single_block_requires_init", failed );
}

/* CMD24 arguments beyond the end of the card are rejected immediately;
   garbage is ignored */
test_return_t
mmc_write_single_block_rejects_out_of_range( void )
{
  const char *filename = "test-mmc-spi-writerange.hdf";
  static const libspectrum_dword arguments[] = {
    TEST_MINIMUM_SECTORS, TEST_MINIMUM_SECTORS + 100, 0xffffffff
  };
  libspectrum_mmc_card *card;
  size_t i;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_write_single_block_rejects_out_of_range",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  for( i = 0; i < sizeof( arguments ) / sizeof( arguments[0] ); i++ ) {

    /* The command response itself is rejected with a parameter error */
    if( mmc_command( card, WRITE_BLOCK, arguments[i] ) !=
        TEST_R1_PARAMETER_ERROR )
      goto done;

    /* The card does not expect a data packet: any bytes sent are
       ignored and nothing is written */
    mmc_send_write_data( card, TEST_WRITE_FILL( 5 ) );

    if( libspectrum_mmc_read( card ) != 0xff ||
        libspectrum_mmc_dirty( card ) )
      goto done;
  }

  /* Nothing was written: the image is untouched and readable */
  if( mmc_command( card, READ_SINGLE_BLOCK, 5 ) == 0x00 &&
      mmc_read_packet( card, TEST_SECTOR_FILL( 5 ) ) )
    failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_write_single_block_rejects_out_of_range",
                            failed );
}

/* An error raised during the CMD24 returned as R1 and the next
   command completes successfully */
test_return_t
mmc_write_parameter_error( void )
{
  const char *filename = "test-mmc-spi-writestale.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_write_parameter_error",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* A rejected write, asking for a sector beyond the boundaries */
  if( mmc_command( card, WRITE_BLOCK, TEST_MINIMUM_SECTORS ) !=
      TEST_R1_PARAMETER_ERROR )
    goto done;

  /* The card does not expect a data packet: any bytes sent are
     ignored and nothing is written */
  mmc_send_write_data( card, TEST_WRITE_FILL( 5 ) );

  if( libspectrum_mmc_read( card ) != 0xff ||
      libspectrum_mmc_dirty( card ) )
    goto done;

  /* The error flags are per-command: the next command gets a fresh
     status, even though the previous command was rejected */
  if( mmc_command( card, READ_SINGLE_BLOCK, 9 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 9 ) ) )
    goto done;

  if( libspectrum_mmc_dirty( card ) ) goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_write_error_flag_persists_until_next_command",
                            failed );
}

/* The CMD32/CMD33/CMD38 erase sequence erases exactly the selected
   range of blocks */
test_return_t
mmc_erase_sequence_erases_block_range( void )
{
  const char *filename = "test-mmc-spi-erase.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_erase_sequence_erases_block_range",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, ERASE_WR_BLK_START, 2 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, 5 ) != 0x00 )
    goto done;

  /* R1 response followed by the busy flag */
  if( mmc_command( card, ERASE, 0 ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x01 )
    goto done;

  if( !libspectrum_mmc_dirty( card ) ) goto done;

  /* The erased sectors read back through the card; their neighbours
     were not erased */
  if( mmc_command( card, READ_SINGLE_BLOCK, 1 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 1 ) ) ||
      mmc_command( card, READ_SINGLE_BLOCK, 3 ) != 0x00 ||
      !mmc_read_packet( card, 0x00 ) ||
      mmc_command( card, READ_SINGLE_BLOCK, 6 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 6 ) ) )
    goto done;

  libspectrum_mmc_commit( card );
  if( libspectrum_mmc_dirty( card ) ) goto done;

  /* Ejecting the card flushes the erased data to the image file */
  libspectrum_mmc_eject( card );
  if( !mmc_file_sector_matches( filename, 1, TEST_SECTOR_FILL( 1 ) ) ||
      !mmc_file_sector_matches( filename, 2, 0x00 ) ||
      !mmc_file_sector_matches( filename, 5, 0x00 ) ||
      !mmc_file_sector_matches( filename, 6, TEST_SECTOR_FILL( 6 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_erase_sequence_erases_block_range", failed );
}

/* The erase commands are illegal while the card is in idle state */
test_return_t
mmc_erase_requires_init( void )
{
  const char *filename = "test-mmc-spi-eraseidle.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_erase_requires_init",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, GO_IDLE_STATE, 0 ) != TEST_R1_IN_IDLE_STATE )
    goto done;

  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  if( mmc_command( card, ERASE_WR_BLK_END, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  if( mmc_command( card, ERASE, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename, "mmc_erase_requires_init",
                            failed );
}

/* The erase commands must be issued in the order CMD32, CMD33, CMD38 */
test_return_t
mmc_erase_sequence_order_enforced( void )
{
  const char *filename = "test-mmc-spi-eraseorder.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_erase_sequence_order_enforced",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* CMD33 without a preceding CMD32 */
  if( mmc_command( card, ERASE_WR_BLK_END, 0 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* CMD38 without a preceding CMD32/CMD33 pair */
  if( mmc_command( card, ERASE, 0 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* A second CMD32 while the sequence is already started */
  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_START, 1 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* A second CMD33 while the sequence is already ended */
  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, 1 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, 2 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* Each error reset the sequence, so CMD38 is still illegal */
  if( mmc_command( card, ERASE, 0 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* A valid sequence still completes */
  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, 2 ) != 0x00 ||
      mmc_command( card, ERASE, 0 ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x01 )
    goto done;

  /* The erased data reads back through the card */
  if( mmc_command( card, READ_SINGLE_BLOCK, 2 ) != 0x00 ||
      !mmc_read_packet( card, 0x00 ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_erase_sequence_order_enforced", failed );
}

/* Erase block arguments beyond the end of the card are rejected */
test_return_t
mmc_erase_rejects_out_of_range( void )
{
  const char *filename = "test-mmc-spi-eraserange.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_erase_rejects_out_of_range",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* Out of range start block */
  if( mmc_command( card, ERASE_WR_BLK_START, TEST_MINIMUM_SECTORS ) !=
      TEST_R1_PARAMETER_ERROR )
    goto done;

  /* High bit start block */
  if( mmc_command( card, ERASE_WR_BLK_START, 0xffffffff ) !=
      TEST_R1_PARAMETER_ERROR )
    goto done;

  /* Valid start block, but out of range end block */
  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, TEST_MINIMUM_SECTORS ) !=
        TEST_R1_PARAMETER_ERROR )
    goto done;

  /* Each error reset the sequence, so the erase is illegal */
  if( mmc_command( card, ERASE, 0 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* Nothing was erased */
  if( mmc_command( card, READ_SINGLE_BLOCK, 1 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 1 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_erase_rejects_out_of_range", failed );
}

/* An end block before the start block is rejected */
test_return_t
mmc_erase_rejects_start_after_end( void )
{
  const char *filename = "test-mmc-spi-eraseorder2.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_erase_rejects_start_after_end",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, ERASE_WR_BLK_START, 5 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, 4 ) != TEST_R1_PARAMETER_ERROR )
    goto done;

  /* The failed sequence was reset */
  if( mmc_command( card, ERASE, 0 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* A valid sequence in the same region still completes */
  if( mmc_command( card, ERASE_WR_BLK_START, 4 ) != 0x00 ||
      mmc_command( card, ERASE_WR_BLK_END, 5 ) != 0x00 ||
      mmc_command( card, ERASE, 0 ) != 0x00 ||
      libspectrum_mmc_read( card ) != 0x01 )
    goto done;

  /* The erased sectors read back through the card */
  if( mmc_command( card, READ_SINGLE_BLOCK, 4 ) != 0x00 ||
      !mmc_read_packet( card, 0x00 ) ||
      mmc_command( card, READ_SINGLE_BLOCK, 5 ) != 0x00 ||
      !mmc_read_packet( card, 0x00 ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_erase_rejects_start_after_end", failed );
}

/* A command which is not part of the erase sequence resets the
   sequence and sets the erase reset bit in its R1 response */
test_return_t
mmc_interleaved_command_resets_erase_sequence( void )
{
  const char *filename = "test-mmc-spi-erasereset.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_interleaved_command_resets_erase_sequence",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0x00 )
    goto done;

  /* An unrelated command: its response carries the erase reset bit,
     but the read itself still succeeds */
  if( mmc_command( card, READ_SINGLE_BLOCK, 3 ) != TEST_R1_ERASE_RESET ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 3 ) ) )
    goto done;

  /* The erase sequence was cleared */
  if( mmc_command( card, ERASE_WR_BLK_END, 5 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  /* And nothing was erased */
  if( mmc_command( card, READ_SINGLE_BLOCK, 3 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 3 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_interleaved_command_resets_erase_sequence",
                            failed );
}

/* libspectrum_mmc_reset returns the card to idle state and clears any
   partially completed command or erase sequence */
test_return_t
mmc_reset_returns_card_to_idle( void )
{
  const char *filename = "test-mmc-spi-reset.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename, "mmc_reset_returns_card_to_idle",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* Start an erase sequence, then reset the card */
  if( mmc_command( card, ERASE_WR_BLK_START, 0 ) != 0x00 ) goto done;

  libspectrum_mmc_reset( card );

  /* The card is back in idle state */
  if( mmc_command( card, SEND_CSD, 0 ) !=
      ( TEST_R1_IN_IDLE_STATE | TEST_R1_ILLEGAL_COMMAND ) )
    goto done;

  /* The erase sequence was cleared */
  libspectrum_mmc_reset( card );
  if( mmc_initialise( card ) ||
      mmc_command( card, ERASE_WR_BLK_END, 0 ) != TEST_R1_ERASE_SEQ_ERROR )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename, "mmc_reset_returns_card_to_idle",
                            failed );
}

/* Ejecting the card makes it inert again, and the card can then be
   re-inserted and used */
test_return_t
mmc_eject_detaches_card_and_allows_reinsert( void )
{
  const char *filename = "test-mmc-spi-eject.hdf";
  libspectrum_mmc_card *card;
  int failed = 1;

  card = mmc_test_setup( filename,
                         "mmc_eject_detaches_card_and_allows_reinsert",
                         TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  if( !card ) return TEST_INCOMPLETE;

  /* Dirty the card, then eject */
  if( mmc_command( card, WRITE_BLOCK, 5 ) != 0x00 ) goto done;
  mmc_send_write_data( card, TEST_WRITE_FILL( 5 ) );
  if( libspectrum_mmc_read( card ) != TEST_DATA_RESPONSE_ACCEPTED )
    goto done;

  libspectrum_mmc_eject( card );

  /* The card is inert and no longer dirty (the cached write was
     discarded) */
  if( libspectrum_mmc_dirty( card ) ||
      libspectrum_mmc_read( card ) != 0xff )
    goto done;

  libspectrum_mmc_write( card, 0x40 | GO_IDLE_STATE );
  if( libspectrum_mmc_read( card ) != 0xff ) goto done;

  /* The uncommitted write never reached the image file */
  if( !mmc_file_sector_matches( filename, 5, TEST_SECTOR_FILL( 5 ) ) )
    goto done;

  /* Re-insert the same image: the card works again */
  if( libspectrum_mmc_insert( card, filename ) ) goto done;

  if( mmc_initialise( card ) ||
      mmc_command( card, READ_SINGLE_BLOCK, 5 ) != 0x00 ||
      !mmc_read_packet( card, TEST_SECTOR_FILL( 5 ) ) )
    goto done;

  failed = 0;

done:
  return mmc_test_teardown( card, filename,
                            "mmc_eject_detaches_card_and_allows_reinsert",
                            failed );
}
/* CMD17 must return exactly one data packet and no more data afterwards */
test_return_t
mmc_read_single_block_no_auto_refill( void )
{
  const char *filename = "test-mmc-single.hdf";
  libspectrum_mmc_card *card = mmc_test_setup(
    filename, "mmc_read_single_block_no_auto_refill",
    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  int failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, READ_SINGLE_BLOCK, 5 ) == 0x00 &&
      mmc_read_packet( card, TEST_SECTOR_FILL( 5 ) ) &&
      /* No further data follows a single block read */
      mmc_read_matches( card, 4, 0xff ) )
    failed = 0;

  return mmc_test_teardown( card, filename,
                            "mmc_read_single_block_no_auto_refill", failed );
}

/* CMD18 streams consecutive sectors after the first packet, with the data
   address advanced by the card itself */
test_return_t
mmc_read_multiple_block_streams_sequential_sectors( void )
{
  const char *filename = "test-mmc-read-multi.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename,
                    "mmc_read_multiple_block_streams_sequential_sectors",
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  int failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, READ_MULTIPLE_BLOCK, 100 ) == 0x00 &&
      /* First packet: command response then the sector data */
      mmc_read_packet( card, TEST_SECTOR_FILL( 100 ) ) &&
      /* The read request which refills the buffer returns 0xff */
      libspectrum_mmc_read( card ) == 0xff &&
      /* Subsequent packets carry no command response */
      mmc_read_packet( card, TEST_SECTOR_FILL( 101 ) ) &&
      libspectrum_mmc_read( card ) == 0xff &&
      mmc_read_packet( card, TEST_SECTOR_FILL( 102 ) ) &&
      /* The host terminates the stream with CMD12, gets "stuff" byte first */
      mmc_command( card, STOP_TRANSMISSION, 0 ) == 0xff &&
      /* The actual R1 response follows */
      mmc_read_matches( card, 1, 0x00 ) &&
      /* Finally, the SPI data line is idle */
      mmc_read_matches( card, 2, 0xff ) )
    failed = 0;

  return mmc_test_teardown(
    card, filename, "mmc_read_multiple_block_streams_sequential_sectors",
    failed );
}

/* Reading past the end of the card terminates the stream with a single
   data error token, after which the card waits for CMD12 */
test_return_t
mmc_read_multiple_block_ends_with_data_error_token( void )
{
  const char *filename = "test-mmc-read-end.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename,
                    "mmc_read_multiple_block_ends_with_data_error_token",
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  int failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  /* Sector 1023 is the last sector of the card */
  if( mmc_command( card, READ_MULTIPLE_BLOCK, 1023 ) == 0x00 &&
      mmc_read_packet( card, TEST_SECTOR_FILL( 1023 ) ) &&
      libspectrum_mmc_read( card ) == 0xff &&
      /* One out of range data error token, not one per read */
      libspectrum_mmc_read( card ) == TEST_DATA_ERROR_OUT_OF_RANGE &&
      mmc_read_matches( card, 8, 0xff ) &&
      /* The card then waits for CMD12 and returns a "stuff" byte */
      mmc_command( card, STOP_TRANSMISSION, 0 ) == 0xff &&
      /* Card sends the actual R1 response */
      mmc_read_matches( card, 1, 0x00 ) &&
      /* Finally, SPI line is in idle state */
      mmc_read_matches( card, 2, 0xff ) &&
      /* And the card carries on normally afterwards */
      mmc_command( card, SET_BLOCKLEN, 0 ) == 0x00 )
    failed = 0;

  return mmc_test_teardown(
    card, filename, "mmc_read_multiple_block_ends_with_data_error_token",
    failed );
}

/* CMD12 during a multiple block read delivers any pending data byte before
   the R1 response */
test_return_t
mmc_read_multiple_block_cmd12_mid_stream( void )
{
  const char *filename = "test-mmc-read-stop.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename,
                    "mmc_read_multiple_block_cmd12_mid_stream",
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  int failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  /* Stop part way through the first packet: the first unread byte of the
     data packet is delivered before the R1 response */
  if( mmc_command( card, READ_MULTIPLE_BLOCK, 100 ) == 0x00 &&
      libspectrum_mmc_read( card ) == TEST_TOKEN_START_BLOCK &&
      mmc_read_matches( card, 100, TEST_SECTOR_FILL( 100 ) ) &&
      mmc_command( card, STOP_TRANSMISSION, 0 ) == TEST_SECTOR_FILL( 100 ) &&
      libspectrum_mmc_read( card ) == 0x00 &&
      mmc_read_matches( card, 2, 0xff ) &&
      /* With the buffer fully consumed, CMD12 returns just the R1 byte */
      mmc_command( card, READ_MULTIPLE_BLOCK, 100 ) == 0x00 &&
      mmc_read_packet( card, TEST_SECTOR_FILL( 100 ) ) &&
      /* CMD12 returns "stuff" byte */
      mmc_command( card, STOP_TRANSMISSION, 0 ) == 0xff &&
      /* Actual R1 response follows */
      mmc_read_matches( card, 1, 0x00 ) &&
      /* Data line goes into idle state */
      mmc_read_matches( card, 2, 0xff ) )
    failed = 0;

  return mmc_test_teardown( card, filename,
                            "mmc_read_multiple_block_cmd12_mid_stream",
                            failed );
}

/* CMD25 writes consecutive sectors, advancing the data address itself, and
   the data reaches the card image */
test_return_t
mmc_write_multiple_block_writes_sequential_sectors( void )
{
  const char *filename = "test-mmc-write-multi.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename,
                    "mmc_write_multiple_block_writes_sequential_sectors",
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  const libspectrum_dword first_sector = 200;
  int i, failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, WRITE_MULTIPLE_BLOCK, first_sector ) != 0x00 ) goto done;

  for( i = 0; i < 3; i++ ) {
    libspectrum_byte fill = TEST_WRITE_FILL( first_sector + i );
    size_t j;

    libspectrum_mmc_write( card, TEST_TOKEN_START_MBWR_BLOCK );
    for( j = 0; j < 512; j++ ) libspectrum_mmc_write( card, fill );
    libspectrum_mmc_write( card, 0 ); /* CRC */
    libspectrum_mmc_write( card, 0 ); /* CRC */

    /* Data response token then the busy flag: the sector was programmed */
    if( libspectrum_mmc_read( card ) != TEST_DATA_RESPONSE_ACCEPTED ) goto done;
    if( libspectrum_mmc_read( card ) != 0x01 ) goto done;
  }

  libspectrum_mmc_write( card, TEST_TOKEN_STOP_TRAN );

  /* The writes must have reached the card image */
  if( !libspectrum_mmc_dirty( card ) ) goto done;

  for( i = 0; i < 3; i++ ) {
    if( mmc_command( card, READ_SINGLE_BLOCK, first_sector + i ) != 0x00 ) goto done;
    if( !mmc_read_packet( card, TEST_WRITE_FILL( first_sector + i ) ) ) goto done;
  }

  /* The card sends a "stuff" byte after CMD12 */
  if( mmc_command( card, STOP_TRANSMISSION, 0 ) != 0xff ) goto done;

  /* Actual R1 response */
  if ( !mmc_read_matches( card, 1, 0x00 ) ) goto done;

  failed = 0;

done:
  return mmc_test_teardown(
    card, filename, "mmc_write_multiple_block_writes_sequential_sectors",
    failed );
}

/* CMD25 arguments beyond the end of the card are rejected without entering
   the data token state */
test_return_t
mmc_write_multiple_block_rejects_out_of_range( void )
{
  const char *filename = "test-mmc-write-range.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename,
                    "mmc_write_multiple_block_rejects_out_of_range",
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  int failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  /* The first sector past the end of the 1024 sector card */
  if( mmc_command( card, WRITE_MULTIPLE_BLOCK, 1024 ) != TEST_R1_PARAMETER_ERROR ) goto done;
  /* A wild high bit argument */
  if( mmc_command( card, WRITE_MULTIPLE_BLOCK, 0xffffffff ) != TEST_R1_PARAMETER_ERROR ) goto done;
  /* No data token state was entered, so a following command is processed
     normally rather than being swallowed as data */
  if( mmc_command( card, SET_BLOCKLEN, 0 ) != 0x00 ) goto done;

  failed = 0;

done:
  return mmc_test_teardown(
    card, filename, "mmc_write_multiple_block_rejects_out_of_range", failed );
}

/* CMD16 is accepted and CMD59 works with the CRC disabled */
test_return_t
mmc_cmd16_cmd59_stubs( void )
{
  const char *filename = "test-mmc-stubs.hdf";
  libspectrum_mmc_card *card =
    mmc_test_setup( filename, "mmc_cmd16_cmd59_stubs",
		    TEST_MINIMUM_SECTORS, 1, 1, 0, 1 );
  int failed = 1;

  if( !card ) return TEST_INCOMPLETE;

  if( mmc_command( card, SET_BLOCKLEN, 512 ) == 0x00 &&
      mmc_command( card, CRC_ON_OFF, 0 ) == 0x00 &&
      /* Turning the CRC back on is not implemented and reported as an
         illegal command */
      mmc_command( card, CRC_ON_OFF, 1 ) == TEST_R1_ILLEGAL_COMMAND &&
      /* The illegal command flag does not persist to the next command */
      mmc_command( card, SET_BLOCKLEN, 0 ) == 0x00 )
    failed = 0;

  return mmc_test_teardown( card, filename, "mmc_cmd16_cmd59_stubs", failed );
}
